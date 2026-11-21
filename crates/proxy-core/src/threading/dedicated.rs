use super::dispatch::dispatch_frames;
use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::frame::IngressFrame;
use crate::handler::Handler;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use tracing::error;

/// Dedicated thread strategy: spawns one dedicated worker thread per input channel.
pub struct DedicatedThreadStrategy {
    step_interval: Duration,
    serialize_handler_access: bool,
}

impl Default for DedicatedThreadStrategy {
    fn default() -> Self {
        Self {
            step_interval: Duration::from_millis(50),
            serialize_handler_access: false,
        }
    }
}

impl DedicatedThreadStrategy {
    pub fn new(serialize_handler_access: bool) -> Self {
        Self {
            step_interval: Duration::from_millis(50),
            serialize_handler_access,
        }
    }
}

impl ExecutionStrategy for DedicatedThreadStrategy {
    fn name(&self) -> &str {
        "dedicated"
    }

    fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        const BATCH_SIZE: usize = 64;

        if input_channels.is_empty() {
            let mut last_step = Instant::now();
            while running.load(Ordering::Relaxed) {
                if last_step.elapsed() >= self.step_interval {
                    handler.step();
                    last_step = Instant::now();
                }
                thread::sleep(Duration::from_millis(10));
            }
            return Ok(());
        }

        let shared_reject: Arc<Option<Box<dyn OutputChannel>>> = Arc::new(reject_channel);
        let handler_mutex: Option<Arc<Mutex<()>>> = if self.serialize_handler_access {
            Some(Arc::new(Mutex::new(())))
        } else {
            None
        };
        let mut join_handles = Vec::with_capacity(input_channels.len());
        let step_interval = self.step_interval;

        for (channel_idx, mut channel) in input_channels.into_iter().enumerate() {
            let r = running.clone();
            let h = handler.clone();
            let reject_ref = shared_reject.clone();
            let mtx_ref = handler_mutex.clone();

            join_handles.push(thread::spawn(move || {
                let mut frames: [IngressFrame; BATCH_SIZE] =
                    std::array::from_fn(|_| IngressFrame::empty());
                let poll_timeout = Some(Duration::from_millis(10));
                let mut last_step = Instant::now();
                let mut invalid_envelope_count: u64 = 0;

                while r.load(Ordering::Relaxed) {
                    if channel.is_ingress_paused() {
                        thread::sleep(Duration::from_millis(1));
                    } else {
                        match channel.receive_batch(&mut frames, poll_timeout) {
                            Ok(n) if n > 0 => {
                                let count = n.min(BATCH_SIZE);
                                dispatch_frames(
                                    h.as_ref(),
                                    channel.name(),
                                    &mut frames[..count],
                                    reject_ref.as_deref(),
                                    &mut invalid_envelope_count,
                                    mtx_ref.as_deref(),
                                );
                            }
                            Ok(_) | Err(ChannelError::Timeout) => {}
                            Err(e) => {
                                error!(channel = %channel.name(), error = %e, "Dedicated poller error");
                            }
                        }
                    }

                    if channel_idx == 0 && last_step.elapsed() >= step_interval {
                        if let Some(m) = mtx_ref.as_deref() {
                            let _guard = m.lock().unwrap();
                            h.step();
                        } else {
                            h.step();
                        }
                        last_step = Instant::now();
                    }
                }
            }));
        }

        for handle in join_handles {
            let _ = handle.join();
        }

        Ok(())
    }
}
