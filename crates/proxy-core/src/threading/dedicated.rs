use super::dispatch::dispatch_frames;
use crate::backend::MessageResultObserver;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::error::ProxyError;
use crate::frame::IngressFrame;
use crate::handler::{DispatchMetrics, Handler};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};
use tracing::error;

/// Dedicated thread strategy: spawns one dedicated worker thread per input channel,
/// while running deterministic `step()` ticks on the coordinator thread.
pub struct DedicatedThreadStrategy {
    step_interval: Duration,
}

impl Default for DedicatedThreadStrategy {
    fn default() -> Self {
        Self {
            step_interval: Duration::from_millis(50),
        }
    }
}

impl DedicatedThreadStrategy {
    pub fn new() -> Self {
        Self::default()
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

        let shared_reject: Arc<Option<Box<dyn OutputChannel>>> = Arc::new(reject_channel);
        let mut join_handles = Vec::with_capacity(input_channels.len());

        for mut channel in input_channels {
            let r = running.clone();
            let h = handler.clone();
            let reject_ref = shared_reject.clone();
            let obs = observer.clone();
            let m = metrics.clone();

            join_handles.push(thread::spawn(move || {
                let mut frames: [IngressFrame; BATCH_SIZE] =
                    std::array::from_fn(|_| IngressFrame::empty());
                let poll_timeout = Some(Duration::from_millis(10));
                let mut invalid_envelope_count: u64 = 0;

                while r.load(Ordering::Relaxed) {
                    if channel.is_ingress_paused() {
                        thread::sleep(Duration::from_millis(1));
                        continue;
                    }

                    match channel.receive_batch(&mut frames, poll_timeout) {
                        Ok(n) if n > 0 => {
                            let count = n.min(BATCH_SIZE);
                            dispatch_frames(
                                h.as_ref(),
                                channel.name(),
                                &mut frames[..count],
                                reject_ref.as_deref(),
                                obs.as_deref(),
                                &mut invalid_envelope_count,
                                &m,
                            );
                        }
                        Ok(_) | Err(ChannelError::Timeout) => {}
                        Err(e) => {
                            error!(channel = %channel.name(), error = %e, "Dedicated poller error");
                        }
                    }
                }
            }));
        }

        // Run deterministic step() ticks on the coordinator thread so a blocked or paused
        // input channel never stalls or drifts step() timing.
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

        for handle in join_handles {
            let _ = handle.join();
        }

        Ok(())
    }
}
