use super::dispatch::dispatch_frames;
use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::envelope::{EnvelopeView, PayloadFormat};
use crate::frame::IngressFrame;
use crate::handler::Handler;
use crossbeam_channel::{bounded, Receiver, SendTimeoutError, Sender};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;
use tracing::{error, info};

/// Thread pool strategy powered by **Crossbeam** lock-free bounded channels,
/// **FNV-1a** per-flow FIFO affinity hashing (when `strict_fifo` is enabled) or shared MPMC
/// work-stealing, queueing zero-copy `IngressFrame`s directly.
pub struct ThreadPoolStrategy {
    worker_threads: usize,
    queue_capacity: usize,
    strict_fifo: bool,
    serialize_handler_access: bool,
    step_interval: Duration,
}

impl Default for ThreadPoolStrategy {
    fn default() -> Self {
        Self {
            worker_threads: 0,
            queue_capacity: 4096,
            strict_fifo: true,
            serialize_handler_access: false,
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
        frame: &IngressFrame,
        num_workers: usize,
    ) -> usize {
        if num_workers <= 1 {
            return 0;
        }

        if frame.format() == PayloadFormat::Enveloped {
            if let Ok(view) = EnvelopeView::try_from(frame.payload()) {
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
        invalid_envelope_count: &mut u64,
        handler_mutex: Option<&Mutex<()>>,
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
                invalid_envelope_count,
                handler_mutex,
            );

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
            serialize_handler_access = self.serialize_handler_access,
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
        let handler_mutex: Option<Arc<Mutex<()>>> = if self.serialize_handler_access {
            Some(Arc::new(Mutex::new(())))
        } else {
            None
        };
        let senders_arc = Arc::new(senders);

        let mut ingress_handles = Vec::with_capacity(input_channels.len());
        let mut parked_channels: Vec<Box<dyn InputChannel>> =
            Vec::with_capacity(input_channels.len());
        let (done_tx, done_rx) = bounded::<Box<dyn InputChannel>>(input_channels.len().max(1));

        for (channel_idx, mut channel) in input_channels.into_iter().enumerate() {
            let r = running.clone();
            let txs = senders_arc.clone();
            let strict_fifo = self.strict_fifo;
            let ch_done_tx = done_tx.clone();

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
                // Return channel to coordinator so StagedPoolWindow / ShmRingBuffer outlives all workers!
                let _ = ch_done_tx.send(channel);
            }));
        }

        // Drop our extra sender references so receivers observe disconnect when ingress threads exit.
        drop(senders_arc);
        drop(done_tx);

        let mut worker_handles = Vec::with_capacity(num_workers);
        for rx in receivers {
            let r_worker = running.clone();
            let h_worker = handler.clone();
            let rej_worker = shared_reject.clone();
            let mtx_worker = handler_mutex.clone();
            let names_worker = channel_names.clone();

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
                        &mut invalid_envelope_count,
                        mtx_worker.as_deref(),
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
                        &mut invalid_envelope_count,
                        mtx_worker.as_deref(),
                    );
                }
            }));
        }

        // Dedicated periodic step() thread (runs even if input_channels is empty).
        let r_step = running.clone();
        let h_step = handler.clone();
        let mtx_step = handler_mutex.clone();
        let step_interval = self.step_interval;
        let step_handle = thread::spawn(move || {
            while r_step.load(Ordering::Relaxed) {
                thread::sleep(step_interval.min(Duration::from_millis(10)));
                if !r_step.load(Ordering::Relaxed) {
                    break;
                }
                if let Some(m) = mtx_step.as_deref() {
                    let _guard = m.lock().unwrap();
                    h_step.step();
                } else {
                    h_step.step();
                }
            }
        });

        for handle in ingress_handles {
            let _ = handle.join();
        }
        while let Ok(ch) = done_rx.recv() {
            parked_channels.push(ch);
        }
        for handle in worker_handles {
            let _ = handle.join();
        }
        let _ = step_handle.join();
        drop(parked_channels);

        Ok(())
    }
}
