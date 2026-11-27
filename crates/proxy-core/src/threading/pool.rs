use super::dispatch::dispatch_frames;
use crate::backend::MessageResultObserver;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::envelope::{EnvelopeView, PayloadFormat};
use crate::error::ProxyError;
use crate::frame::IngressFrame;
use crate::handler::{DispatchMetrics, Handler};
use crossbeam_channel::{bounded, Receiver, SendTimeoutError, Sender};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};
use tracing::{error, info};

/// Thread pool strategy powered by **Crossbeam** lock-free bounded channels,
/// **FNV-1a** per-flow FIFO affinity hashing (when `strict_fifo` is enabled) or shared MPMC
/// work-stealing, queueing zero-copy `IngressFrame`s directly.
pub struct ThreadPoolStrategy {
    worker_threads: usize,
    queue_capacity: usize,
    strict_fifo: bool,
    step_interval: Duration,
}

impl Default for ThreadPoolStrategy {
    fn default() -> Self {
        Self {
            worker_threads: 0,
            queue_capacity: 4096,
            strict_fifo: true,
            step_interval: Duration::from_millis(50),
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

    pub fn with_options(worker_threads: usize, queue_capacity: usize, strict_fifo: bool) -> Self {
        Self {
            worker_threads,
            queue_capacity,
            strict_fifo,
            ..Self::default()
        }
    }

    /// Hashes channel index + protocol + opaque metadata bytes via `FxHasher` to pin flow to a consistent worker.
    pub fn compute_flow_worker_index(
        channel_idx: usize,
        frame: &IngressFrame,
        num_workers: usize,
    ) -> usize {
        if num_workers <= 1 {
            return 0;
        }

        if frame.format() == PayloadFormat::Enveloped {
            if let Ok(view) = EnvelopeView::parse_unbounded(frame.payload()) {
                let meta = view.metadata();
                if !meta.is_empty() {
                    use std::hash::Hasher;
                    let mut hasher = rustc_hash::FxHasher::default();
                    hasher.write_usize(channel_idx);
                    hasher.write_u8(view.protocol());
                    hasher.write(meta);
                    return (hasher.finish() as usize) % num_workers;
                }
            }
        }

        channel_idx % num_workers
    }

    fn enqueue_with_backpressure(
        tx: &Sender<IngressFrame>,
        mut frame: IngressFrame,
        running: &AtomicBool,
    ) {
        while running.load(Ordering::Relaxed) {
            match tx.send_timeout(frame, Duration::from_millis(10)) {
                Ok(()) => return,
                Err(SendTimeoutError::Timeout(returned)) => {
                    frame = returned;
                }
                Err(SendTimeoutError::Disconnected(_)) => return,
            }
        }
    }

    fn drain_and_dispatch(
        frames: &mut [IngressFrame],
        channel_names: &[Arc<str>],
        handler: &dyn Handler,
        reject_channel: Option<&dyn OutputChannel>,
        observer: Option<&dyn MessageResultObserver>,
        invalid_envelope_count: &mut u64,
        metrics: &DispatchMetrics,
    ) {
        let total = frames.len();
        let mut batch_start = 0;

        // Group consecutive frames from the same input channel so on_batch_received() runs vectorized.
        while batch_start < total {
            let ch_idx = frames[batch_start].channel_idx();
            let mut batch_end = batch_start + 1;
            while batch_end < total && frames[batch_end].channel_idx() == ch_idx {
                batch_end += 1;
            }

            let ch_name = channel_names
                .get(ch_idx as usize)
                .map(|s| s.as_ref())
                .unwrap_or("");

            dispatch_frames(
                handler,
                ch_name,
                &mut frames[batch_start..batch_end],
                reject_channel,
                observer,
                invalid_envelope_count,
                metrics,
            );

            batch_start = batch_end;
        }
    }

    pub(crate) fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        observer: Option<Arc<dyn MessageResultObserver>>,
        running: Arc<AtomicBool>,
        metrics: &DispatchMetrics,
    ) -> Result<(), ProxyError> {
        const BATCH_SIZE: usize = 64;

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
            "Initialized thread pool strategy with zero-copy IngressFrame queues"
        );

        let channel_names: Arc<[Arc<str>]> = input_channels
            .iter()
            .map(|c| Arc::from(c.name()))
            .collect::<Vec<_>>()
            .into();

        let mut senders: Vec<Sender<IngressFrame>> = Vec::with_capacity(num_workers);
        let mut receivers: Vec<Receiver<IngressFrame>> = Vec::with_capacity(num_workers);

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
        let senders_arc = Arc::new(senders);
        let mut ingress_handles = Vec::with_capacity(input_channels.len());

        for (channel_idx, mut channel) in input_channels.into_iter().enumerate() {
            let r = running.clone();
            let txs = senders_arc.clone();
            let strict_fifo = self.strict_fifo;

            ingress_handles.push(thread::spawn(move || {
                let poll_timeout = Some(Duration::from_millis(10));
                let mut frames: [IngressFrame; BATCH_SIZE] =
                    std::array::from_fn(|_| IngressFrame::empty());

                while r.load(Ordering::Relaxed) {
                    if channel.is_ingress_paused() {
                        thread::sleep(Duration::from_millis(1));
                        continue;
                    }

                    match channel.receive_batch(&mut frames, poll_timeout) {
                        Ok(n) if n > 0 => {
                            let count = n.min(BATCH_SIZE);
                            for frame in &mut frames[..count] {
                                frame.set_channel_idx(channel_idx as u16);
                                let target_worker = if strict_fifo {
                                    Self::compute_flow_worker_index(channel_idx, frame, num_workers)
                                } else {
                                    0
                                };
                                let moved = std::mem::take(frame);
                                Self::enqueue_with_backpressure(&txs[target_worker], moved, &r);
                            }
                        }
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
        for rx in receivers {
            let r_worker = running.clone();
            let h_worker = handler.clone();
            let rej_worker = shared_reject.clone();
            let obs_worker = observer.clone();
            let names_worker = channel_names.clone();
            let m_worker = metrics.clone();

            worker_handles.push(thread::spawn(move || {
                let mut invalid_envelope_count: u64 = 0;
                let mut batch: Vec<IngressFrame> = Vec::with_capacity(BATCH_SIZE);

                while r_worker.load(Ordering::Relaxed) {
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
                        &names_worker,
                        h_worker.as_ref(),
                        rej_worker.as_deref(),
                        obs_worker.as_deref(),
                        &mut invalid_envelope_count,
                        &m_worker,
                    );
                }

                // Drain any remaining in-flight frames after `running` flips to false.
                loop {
                    batch.clear();
                    while batch.len() < BATCH_SIZE {
                        match rx.try_recv() {
                            Ok(t) => batch.push(t),
                            Err(_) => break,
                        }
                    }
                    if batch.is_empty() {
                        break;
                    }
                    Self::drain_and_dispatch(
                        &mut batch,
                        &names_worker,
                        h_worker.as_ref(),
                        rej_worker.as_deref(),
                        obs_worker.as_deref(),
                        &mut invalid_envelope_count,
                        &m_worker,
                    );
                }
            }));
        }

        // Run deterministic step() ticks on the coordinator thread.
        let mut last_step = Instant::now();
        while running.load(Ordering::Relaxed) {
            thread::sleep(self.step_interval.min(Duration::from_millis(10)));
            if !running.load(Ordering::Relaxed) {
                break;
            }
            if last_step.elapsed() >= self.step_interval {
                handler.step();
                last_step = Instant::now();
            }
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
