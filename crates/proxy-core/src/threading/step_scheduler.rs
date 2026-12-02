use crate::handler::{Handler, StepAction};
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::{Duration, Instant};

const MAX_SLEEP_CHUNK: Duration = Duration::from_millis(10);

/// Computes the next scheduled deadline for `step()`, or `None` for [`StepAction::RepeatNever`].
pub fn compute_next_deadline(
    action: StepAction,
    step_start: Instant,
    step_end: Instant,
) -> Option<Instant> {
    match action {
        StepAction::RepeatNow => Some(step_end),
        StepAction::RepeatAfter(delay) => {
            if delay.is_zero() {
                Some(step_end)
            } else {
                Some(step_end + delay)
            }
        }
        StepAction::RepeatEvery(interval) => {
            if interval.is_zero() {
                Some(step_end)
            } else {
                let target = step_start + interval;
                Some(target.max(step_end))
            }
        }
        StepAction::RepeatNever => None,
    }
}

/// Sleeps until `deadline`, waking promptly if `running` becomes false.
pub fn wait_until(deadline: Instant, running: &AtomicBool) {
    while running.load(Ordering::Relaxed) {
        let now = Instant::now();
        if now >= deadline {
            return;
        }
        thread::sleep((deadline - now).min(MAX_SLEEP_CHUNK));
    }
}

/// Sleeps until `running` becomes false.
pub fn wait_for_stop(running: &AtomicBool) {
    while running.load(Ordering::Relaxed) {
        thread::sleep(MAX_SLEEP_CHUNK);
    }
}

/// Runs the coordinator `step()` loop until `running` becomes false.
///
/// If `step()` returns [`StepAction::RepeatNever`], stops invoking `step()` and waits
/// until `running` becomes false so the coordinator can join worker threads on shutdown.
pub fn run_coordinator_step_loop(handler: &dyn Handler, running: &AtomicBool) {
    while running.load(Ordering::Relaxed) {
        let step_start = Instant::now();
        let action = handler.step();
        let step_end = Instant::now();

        match compute_next_deadline(action, step_start, step_end) {
            Some(deadline) => wait_until(deadline, running),
            None => {
                wait_for_stop(running);
                return;
            }
        }
    }
}
