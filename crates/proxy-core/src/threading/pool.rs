use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::diagnostics::should_log_event_count;
use crate::envelope::EnvelopeView;
use crate::handler::Handler;
use crate::lease::Settlement;
use crate::pool::BufferPool;
use crate::result::MessageResult;
use crate::scratch::{IngressTarget, PooledScratch};
use crate::task::{MessageTask, TASK_INLINE_CAPACITY};
use crate::telemetry::{now_epoch_ns, MetricsRegistry};
use crossbeam_channel::{bounded, Receiver, Sender};
use rayon::ThreadPoolBuilder;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use tracing::{debug, error, info, warn};

/// Work-stealing thread pool strategy powered by **Crossbeam** lock-free channels,
/// **Rayon** worker thread pool, **FNV-1a** per-flow FIFO affinity hashing, and
/// **zero-allocation** small buffer optimization (SBO) with stationary `BufferPool`.
pub struct ThreadPoolStrategy {
    worker_threads: usize,
    queue_capacity: usize,
    step_interval: Duration,
    buffer_pool: BufferPool,
}

impl Default for ThreadPoolStrategy {
    fn default() -> Self {
        Self {
            worker_threads: 0,
            queue_capacity: 4096,
            step_interval: Duration::from_millis(50),
            buffer_pool: BufferPool::default(),
        }
    }
}

impl ThreadPoolStrategy {
    pub fn new(worker_threads: usize, queue_capacity: usize) -> Self {
        Self {
            worker_threads,
            queue_capacity,
            step_interval: Duration::from_millis(50),
            buffer_pool: BufferPool::default(),
        }
    }

    /// FNV-1a mix of channel index + protocol + opaque metadata bytes to pin flow to a consistent worker.
    /// Matches `Core::Threading::computeFlowWorkerIndex`.
    pub fn compute_flow_worker_index(
        channel_idx: usize,
        raw_packet: &[u8],
        num_workers: usize,
    ) -> usize {
        if num_workers <= 1 {
            return 0;
        }

        if let Ok(view) = EnvelopeView::try_from(raw_packet) {
            let meta = view.metadata();
            if !meta.is_empty() {
                let mut hash: u64 = 14695981039346656037_u64 ^ (channel_idx as u64);
                hash = (hash ^ (view.protocol() as u64)).wrapping_mul(1099511628211_u64);
                for &b in meta {
                    hash = (hash ^ (b as u64)).wrapping_mul(1099511628211_u64);
                }
                return (hash as usize) % num_workers;
            }
        }

        channel_idx % num_workers
    }
}

impl ExecutionStrategy for ThreadPoolStrategy {
    fn name(&self) -> &str {
        "thread_pool"
    }

    fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        output_channels: Vec<Box<dyn OutputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        let mut builder = ThreadPoolBuilder::new();
        if self.worker_threads > 0 {
            builder = builder.num_threads(self.worker_threads);
        }
        let pool = builder.build()?;
        let num_workers = pool.current_num_threads();

        info!(
            threads = num_workers,
            capacity = self.queue_capacity,
            "Initialized Rayon thread pool with zero-allocation task queues"
        );

        let mut senders = Vec::with_capacity(num_workers);
        let mut receivers = Vec::with_capacity(num_workers);
        for _ in 0..num_workers {
            let (tx, rx): (Sender<MessageTask>, Receiver<MessageTask>) =
                bounded(self.queue_capacity);
            senders.push(tx);
            receivers.push(rx);
        }

        let shared_output = Arc::new(Mutex::new(output_channels));
        let shared_reject = Arc::new(Mutex::new(reject_channel));
        let mut ingress_handles = Vec::with_capacity(input_channels.len());
        let senders_arc = Arc::new(senders);
        let pool_ref = self.buffer_pool.clone();

        for (channel_idx, mut channel) in input_channels.into_iter().enumerate() {
            let r = running.clone();
            let txs = senders_arc.clone();
            let invalid_counter = Arc::new(AtomicU64::new(0));
            let bpool = pool_ref.clone();

            ingress_handles.push(thread::spawn(move || {
                let poll_timeout = Some(Duration::from_millis(10));
                let mut scratch = PooledScratch::new();
                let own_memory = channel.provides_own_memory();

                while r.load(Ordering::Relaxed) {
                    let ((recv_res, raw_ptr, mut lease), target) =
                        scratch.with_slot(own_memory, &bpool, |slot| {
                            let res = channel.receive_slot(slot, poll_timeout);
                            let ptr = slot.filled_bytes().as_ptr();
                            let lease = std::mem::take(&mut slot.lease);
                            (res, ptr, lease)
                        });

                    let read = match recv_res {
                        Ok(n) if n > 0 => n,
                        Ok(_) | Err(ChannelError::Timeout) => continue,
                        Err(e) => {
                            error!(channel = %channel.name(), error = %e, "Ingress poller error");
                            break;
                        }
                    };

                    let raw_slice = unsafe { std::slice::from_raw_parts(raw_ptr, read) };
                    let metrics = MetricsRegistry::global();

                    let target_worker = match EnvelopeView::try_from(raw_slice) {
                        Ok(v) => {
                            let now_ns = now_epoch_ns();
                            let ts_ns = v.timestamp_ns();
                            if ts_ns > 0 && now_ns >= ts_ns {
                                metrics.latency_histogram("message_processing_duration_us")
                                    .observe((now_ns - ts_ns) as f64 / 1000.0);
                            }
                            metrics.counter("messages_ingress_total").increment();
                            metrics.counter("bytes_ingress_total").add(read as u64);
                            Self::compute_flow_worker_index(channel_idx, raw_slice, num_workers)
                        }
                        Err(e) => {
                            lease.reject();
                            let cnt = invalid_counter.fetch_add(1, Ordering::Relaxed) + 1;
                            metrics.counter("messages_dropped_total").increment();
                            if should_log_event_count(cnt) {
                                warn!(
                                    channel = %channel.name(),
                                    error = %e,
                                    count = cnt,
                                    "Discarding malformed envelope"
                                );
                            }
                            continue;
                        }
                    };

                    // Construct zero-allocation MessageTask using clean IngressTarget:
                    let ch_name = channel.name().to_string();
                    let task = match target {
                        IngressTarget::OwnMemory => {
                            MessageTask::new_leased(ch_name, raw_ptr, read, lease)
                        }
                        IngressTarget::Pooled(mut pooled) => {
                            pooled.set_len(read);
                            if read <= TASK_INLINE_CAPACITY {
                                let t = MessageTask::new_inline(ch_name, pooled.as_slice());
                                drop(pooled);
                                t
                            } else {
                                MessageTask::new_pooled(ch_name, pooled)
                            }
                        }
                        IngressTarget::Fallback => {
                            if read <= TASK_INLINE_CAPACITY {
                                MessageTask::new_inline(ch_name, raw_slice)
                            } else {
                                MessageTask::new_heap(ch_name, raw_slice.to_vec())
                            }
                        }
                    };

                    let _ = txs[target_worker].send_timeout(task, Duration::from_millis(50));
                }
            }));
        }

        let r = running.clone();
        let h = handler.clone();
        let out_ref = shared_output.clone();
        let rej_ref = shared_reject.clone();
        let step_interval = self.step_interval;

        pool.scope(|s| {
            for (worker_id, rx) in receivers.into_iter().enumerate() {
                let r_worker = r.clone();
                let h_worker = h.clone();
                let out_worker = out_ref.clone();
                let rej_worker = rej_ref.clone();

                s.spawn(move |_| {
                    let mut last_step = Instant::now();
                    while r_worker.load(Ordering::Relaxed) {
                        if worker_id == 0 && last_step.elapsed() >= step_interval {
                            h_worker.step();
                            last_step = Instant::now();
                        }

                        let mut task = match rx.recv_timeout(Duration::from_millis(10)) {
                            Ok(t) => t,
                            Err(crossbeam_channel::RecvTimeoutError::Timeout) => continue,
                            Err(crossbeam_channel::RecvTimeoutError::Disconnected) => break,
                        };

                        Self::dispatch_task(&mut task, h_worker.as_ref(), &out_worker, &rej_worker);
                    }
                });
            }
        });

        for handle in ingress_handles {
            let _ = handle.join();
        }

        Ok(())
    }
}

impl ThreadPoolStrategy {
    fn dispatch_task(
        task: &mut MessageTask,
        handler: &dyn Handler,
        shared_output: &Arc<Mutex<Vec<Box<dyn OutputChannel>>>>,
        shared_reject: &Arc<Mutex<Option<Box<dyn OutputChannel>>>>,
    ) {
        let raw_bytes = task.payload_slice();

        let Ok(view) = EnvelopeView::try_from(raw_bytes) else {
            task.lease.reject();
            return;
        };

        let result = handler.on_message_received(task.channel_name(), &view);
        match result {
            MessageResult::Forwarded { channel: target } => {
                let mut outs = shared_output.lock().unwrap();
                if let Some(target_name) = target.as_deref() {
                    if let Some(out) = outs.iter_mut().find(|ch| ch.name() == target_name) {
                        let _ = out.send(raw_bytes);
                    }
                } else {
                    for out in outs.iter_mut() {
                        let _ = out.send(raw_bytes);
                    }
                }
                task.lease.settle(Settlement::Ack);
            }
            MessageResult::Consumed => {
                task.lease.settle(Settlement::Ack);
            }
            MessageResult::Dropped(err) => {
                if let Some(dlq) = shared_reject.lock().unwrap().as_mut() {
                    if let Err(e) = dlq.send(raw_bytes) {
                        MetricsRegistry::global().counter("dlq_overflow_dropped_total").increment();
                        warn!(
                            reject_channel = %dlq.name(),
                            error = %e,
                            "Reject channel full or write failed"
                        );
                    }
                }
                task.lease.settle(Settlement::Reject);
                debug!(channel = %task.channel_name(), error = %err, "Message dropped");
            }
        }
    }
}
