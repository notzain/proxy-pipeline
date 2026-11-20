use super::dispatch::dispatch_received_batch;
use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::envelope::{EnvelopeView, PayloadFormat};
use crate::handler::Handler;
use crate::lease::Lease;
use crate::pool::BufferPool;
use crate::scratch::{IngressBuffer, PooledScratch};
use crate::task::{MessageTask, TASK_INLINE_CAPACITY};
use crossbeam_channel::{bounded, Receiver, SendTimeoutError, Sender};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use tracing::{error, info};

/// Thread pool strategy powered by **Crossbeam** lock-free bounded channels,
/// **FNV-1a** per-flow FIFO affinity hashing (when `strict_fifo` is enabled) or shared MPMC
/// work-stealing, and **zero-allocation** small buffer optimization (SBO) with stationary `BufferPool`.
pub struct ThreadPoolStrategy {
    worker_threads: usize,
    queue_capacity: usize,
    strict_fifo: bool,
    serialize_handler_access: bool,
    step_interval: Duration,
    buffer_pool: BufferPool,
}

impl Default for ThreadPoolStrategy {
    fn default() -> Self {
        Self {
            worker_threads: 0,
            queue_capacity: 4096,
            strict_fifo: true,
            serialize_handler_access: false,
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
            ..Self::default()
        }
    }

    pub fn with_options(
        worker_threads: usize,
        queue_capacity: usize,
        strict_fifo: bool,
        serialize_handler_access: bool,
    ) -> Self {
        Self {
            worker_threads,
            queue_capacity,
            strict_fifo,
            serialize_handler_access,
            ..Self::default()
        }
    }

    /// FNV-1a mix of channel index + protocol + opaque metadata bytes to pin flow to a consistent worker.
    /// Matches `Core::Threading::computeFlowWorkerIndex`.
    pub fn compute_flow_worker_index(
        channel_idx: usize,
        raw_packet: &[u8],
        format: PayloadFormat,
        num_workers: usize,
    ) -> usize {
        if num_workers <= 1 {
            return 0;
        }

        if format == PayloadFormat::Enveloped {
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
        }

        channel_idx % num_workers
    }

    fn enqueue_with_backpressure(
        tx: &Sender<MessageTask>,
        mut task: MessageTask,
        running: &AtomicBool,
    ) {
        while running.load(Ordering::Relaxed) {
            match tx.send_timeout(task, Duration::from_millis(10)) {
                Ok(()) => return,
                Err(SendTimeoutError::Timeout(returned)) => {
                    task = returned;
                }
                Err(SendTimeoutError::Disconnected(_)) => return,
            }
        }
    }

    fn drain_and_dispatch(
        tasks: &mut [MessageTask],
        handler: &dyn Handler,
        reject_channel: Option<&dyn OutputChannel>,
        invalid_envelope_count: &mut u64,
        handler_mutex: Option<&Mutex<()>>,
    ) {
        const STACK_BATCH: usize = 32;
        let total = tasks.len();
        let mut batch_start = 0;

        // Group consecutive tasks from the same input channel so on_batch_received() runs vectorized.
        while batch_start < total {
            let mut batch_end = batch_start + 1;
            {
                let ch_name = tasks[batch_start].channel_name();
                while batch_end < total && tasks[batch_end].channel_name() == ch_name {
                    batch_end += 1;
                }
            }

            let span_count = batch_end - batch_start;
            if span_count <= STACK_BATCH {
                let mut leases: [Lease; STACK_BATCH] = std::array::from_fn(|_| Lease::empty());
                let mut formats = [PayloadFormat::Enveloped; STACK_BATCH];
                let mut raw_messages: [&[u8]; STACK_BATCH] = [&[]; STACK_BATCH];

                for (i, t) in tasks[batch_start..batch_end].iter_mut().enumerate() {
                    formats[i] = t.format();
                    leases[i] = t.take_lease();
                }
                for (i, t) in tasks[batch_start..batch_end].iter().enumerate() {
                    raw_messages[i] = t.payload_slice();
                }

                let ch_name = tasks[batch_start].channel_name();
                dispatch_received_batch(
                    handler,
                    ch_name,
                    &raw_messages[..span_count],
                    &formats[..span_count],
                    &mut leases[..span_count],
                    reject_channel,
                    invalid_envelope_count,
                    handler_mutex,
                );
            } else {
                let mut leases: Vec<Lease> = Vec::with_capacity(span_count);
                let mut formats: Vec<PayloadFormat> = Vec::with_capacity(span_count);
                for t in &mut tasks[batch_start..batch_end] {
                    formats.push(t.format());
                    leases.push(t.take_lease());
                }
                let raw_messages: Vec<&[u8]> = tasks[batch_start..batch_end]
                    .iter()
                    .map(|t| t.payload_slice())
                    .collect();

                let ch_name = tasks[batch_start].channel_name();
                dispatch_received_batch(
                    handler,
                    ch_name,
                    &raw_messages,
                    &formats,
                    &mut leases,
                    reject_channel,
                    invalid_envelope_count,
                    handler_mutex,
                );
            }

            batch_start = batch_end;
        }
    }
}

impl ExecutionStrategy for ThreadPoolStrategy {
    fn name(&self) -> &str {
        "thread_pool"
    }

    fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        const BATCH_SIZE: usize = 32;

        let num_workers = if self.worker_threads > 0 {
            self.worker_threads
        } else {
            thread::available_parallelism()
                .map(|n| n.get())
                .unwrap_or(4)
        };

        info!(
            threads = num_workers,
            capacity = self.queue_capacity,
            strict_fifo = self.strict_fifo,
            serialize_handler_access = self.serialize_handler_access,
            "Initialized thread pool strategy with zero-allocation task queues"
        );

        let mut senders: Vec<Sender<MessageTask>> = Vec::with_capacity(num_workers);
        let mut receivers: Vec<Receiver<MessageTask>> = Vec::with_capacity(num_workers);

        if self.strict_fifo {
            for _ in 0..num_workers {
                let (tx, rx) = bounded(self.queue_capacity);
                senders.push(tx);
                receivers.push(rx);
            }
        } else {
            let (tx, rx) = bounded(self.queue_capacity);
            for _ in 0..num_workers {
                senders.push(tx.clone());
                receivers.push(rx.clone());
            }
        }

        let shared_reject: Arc<Option<Box<dyn OutputChannel>>> = Arc::new(reject_channel);
        let handler_mutex: Option<Arc<Mutex<()>>> = if self.serialize_handler_access {
            Some(Arc::new(Mutex::new(())))
        } else {
            None
        };
        let senders_arc = Arc::new(senders);
        let pool_ref = self.buffer_pool.clone();

        let mut ingress_handles = Vec::with_capacity(input_channels.len());
        for (channel_idx, mut channel) in input_channels.into_iter().enumerate() {
            let r = running.clone();
            let txs = senders_arc.clone();
            let bpool = pool_ref.clone();
            let strict_fifo = self.strict_fifo;

            ingress_handles.push(thread::spawn(move || {
                let poll_timeout = Some(Duration::from_millis(10));
                let mut scratch = PooledScratch::<BATCH_SIZE>::new();
                let ch_name: Arc<str> = Arc::from(channel.name());

                while r.load(Ordering::Relaxed) {
                    let recv_res = scratch.receive_batch(
                        channel.as_mut(),
                        &bpool,
                        poll_timeout,
                        |buf, format, lease| {
                            let target_worker = if strict_fifo {
                                let raw_slice = match &buf {
                                    IngressBuffer::Leased(slice) => slice.as_slice(),
                                    IngressBuffer::Pooled(pb) => pb.as_slice(),
                                    IngressBuffer::Fallback(vec) => vec.as_slice(),
                                };
                                Self::compute_flow_worker_index(
                                    channel_idx,
                                    raw_slice,
                                    format,
                                    num_workers,
                                )
                            } else {
                                0
                            };

                            let task = match buf {
                                IngressBuffer::Leased(slice) => {
                                    MessageTask::new_leased(Arc::clone(&ch_name), slice)
                                }
                                IngressBuffer::Pooled(pb) => {
                                    if pb.len() <= TASK_INLINE_CAPACITY {
                                        MessageTask::new_inline(Arc::clone(&ch_name), pb.as_slice())
                                            .with_lease(lease)
                                    } else {
                                        MessageTask::new_pooled(Arc::clone(&ch_name), pb)
                                            .with_lease(lease)
                                    }
                                }
                                IngressBuffer::Fallback(vec) => {
                                    if vec.len() <= TASK_INLINE_CAPACITY {
                                        MessageTask::new_inline(Arc::clone(&ch_name), &vec)
                                            .with_lease(lease)
                                    } else {
                                        MessageTask::new_heap(Arc::clone(&ch_name), vec)
                                            .with_lease(lease)
                                    }
                                }
                            };

                            Self::enqueue_with_backpressure(&txs[target_worker], task, &r);
                        },
                    );

                    match recv_res {
                        Ok(_) | Err(ChannelError::Timeout) => {}
                        Err(e) => {
                            error!(channel = %channel.name(), error = %e, "Ingress poller error");
                            break;
                        }
                    }
                }
            }));
        }

        // Drop our extra sender references so receivers observe disconnect when ingress threads exit.
        drop(senders_arc);

        let mut worker_handles = Vec::with_capacity(num_workers);
        let step_interval = self.step_interval;

        for (worker_id, rx) in receivers.into_iter().enumerate() {
            let r_worker = running.clone();
            let h_worker = handler.clone();
            let rej_worker = shared_reject.clone();
            let mtx_worker = handler_mutex.clone();

            worker_handles.push(thread::spawn(move || {
                let mut last_step = Instant::now();
                let mut invalid_envelope_count: u64 = 0;
                let mut batch: Vec<MessageTask> = Vec::with_capacity(BATCH_SIZE);

                while r_worker.load(Ordering::Relaxed) {
                    if worker_id == 0 && last_step.elapsed() >= step_interval {
                        if let Some(m) = mtx_worker.as_deref() {
                            let _guard = m.lock().unwrap();
                            h_worker.step();
                        } else {
                            h_worker.step();
                        }
                        last_step = Instant::now();
                    }

                    let first = match rx.recv_timeout(Duration::from_millis(10)) {
                        Ok(t) => t,
                        Err(crossbeam_channel::RecvTimeoutError::Timeout) => continue,
                        Err(crossbeam_channel::RecvTimeoutError::Disconnected) => break,
                    };

                    batch.clear();
                    batch.push(first);
                    while batch.len() < BATCH_SIZE {
                        match rx.try_recv() {
                            Ok(t) => batch.push(t),
                            Err(_) => break,
                        }
                    }

                    Self::drain_and_dispatch(
                        &mut batch,
                        h_worker.as_ref(),
                        rej_worker.as_deref(),
                        &mut invalid_envelope_count,
                        mtx_worker.as_deref(),
                    );
                }
            }));
        }

        for handle in ingress_handles {
            let _ = handle.join();
        }
        for handle in worker_handles {
            let _ = handle.join();
        }

        Ok(())
    }
}
