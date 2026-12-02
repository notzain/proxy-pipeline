use proxy_core::channel::OutputChannel;
use proxy_core::config::Config;
use proxy_core::envelope::MessageView;
use proxy_core::error::ProxyError;
use proxy_core::handler::{ConfigurableHandler, Handler, StepAction};
use proxy_core::result::MessageResult;
use proxy_core::telemetry::now_epoch_ns;
use proxy_core::traits::{HandlerProtocol, HandlerRole};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};
use tracing::info;

/// High-performance sink measuring throughput (msg/s), bandwidth (MB/s), and latency.
pub struct PerfSinkHandler {
    // Cumulative metrics across entire benchmark run
    total_received: AtomicU64,
    total_bytes_cumulative: AtomicU64,
    latency_sum_ns_cumulative: AtomicU64,
    latency_samples_cumulative: AtomicU64,
    benchmark_start: OnceLock<Instant>,

    // Window metrics for intermediate heartbeat
    msg_count_window: AtomicU64,
    bytes_window: AtomicU64,
    latency_sum_ns_window: AtomicU64,
    latency_samples_window: AtomicU64,
    last_window_report: Mutex<Instant>,

    report_interval_ms: u64,
    target_count: u64,
}

impl Default for PerfSinkHandler {
    fn default() -> Self {
        Self {
            total_received: AtomicU64::new(0),
            total_bytes_cumulative: AtomicU64::new(0),
            latency_sum_ns_cumulative: AtomicU64::new(0),
            latency_samples_cumulative: AtomicU64::new(0),
            benchmark_start: OnceLock::new(),

            msg_count_window: AtomicU64::new(0),
            bytes_window: AtomicU64::new(0),
            latency_sum_ns_window: AtomicU64::new(0),
            latency_samples_window: AtomicU64::new(0),
            last_window_report: Mutex::new(Instant::now()),

            report_interval_ms: 1000,
            target_count: 0,
        }
    }
}

impl ConfigurableHandler for PerfSinkHandler {
    fn from_config(
        config: &Config,
        _output_channels: Vec<Box<dyn OutputChannel>>,
    ) -> Result<Self, ProxyError> {
        let report_interval_ms = config.get_or("perf.interval_ms", 1000);
        let target_count = config.get_or("perf.target_count", 0);
        info!(
            interval_ms = report_interval_ms,
            target_count,
            "PerfSinkHandler configured with end-to-end benchmark tracking"
        );
        Ok(Self {
            report_interval_ms,
            target_count,
            ..Self::default()
        })
    }
}

impl Handler for PerfSinkHandler {
    fn role(&self) -> HandlerRole {
        HandlerRole::ExternalEgress
    }

    fn protocol(&self) -> HandlerProtocol {
        HandlerProtocol::NONE
    }

    fn on_message_received(&self, _channel_name: &str, message: &MessageView<'_>) -> MessageResult {
        // Start benchmark wall-clock timing upon arrival of first message
        let total = self.total_received.fetch_add(1, Ordering::Relaxed) + 1;
        if total == 1 {
            let _ = self.benchmark_start.get_or_init(Instant::now);
        }

        self.msg_count_window.fetch_add(1, Ordering::Relaxed);
        let len = message.len() as u64;
        self.bytes_window.fetch_add(len, Ordering::Relaxed);
        self.total_bytes_cumulative
            .fetch_add(len, Ordering::Relaxed);

        // Latency measurement from envelope ingress timestamp
        let now_ns = now_epoch_ns();

        let ingress_ts = message.timestamp_ns();
        if ingress_ts > 0 && now_ns >= ingress_ts {
            let lat_ns = now_ns - ingress_ts;
            self.latency_sum_ns_window
                .fetch_add(lat_ns, Ordering::Relaxed);
            self.latency_samples_window.fetch_add(1, Ordering::Relaxed);
            self.latency_sum_ns_cumulative
                .fetch_add(lat_ns, Ordering::Relaxed);
            self.latency_samples_cumulative
                .fetch_add(1, Ordering::Relaxed);
        }

        if self.target_count > 0 && total >= self.target_count {
            self.print_final_summary();
        }

        MessageResult::Consumed
    }

    fn on_batch_received(
        &self,
        _channel_name: &str,
        messages: &[MessageView<'_>],
        out_results: &mut [MessageResult],
    ) {
        let count = messages.len().min(out_results.len());
        if count == 0 {
            return;
        }

        let prev_total = self.total_received.fetch_add(count as u64, Ordering::Relaxed);
        if prev_total == 0 {
            let _ = self.benchmark_start.get_or_init(Instant::now);
        }

        let now_ns = now_epoch_ns();

        let mut batch_bytes: u64 = 0;
        let mut batch_lat_ns: u64 = 0;
        let mut batch_lat_samples: u64 = 0;

        for (i, msg) in messages[..count].iter().enumerate() {
            batch_bytes += msg.len() as u64;
            let ingress_ts = msg.timestamp_ns();
            if ingress_ts > 0 && now_ns >= ingress_ts {
                batch_lat_ns += now_ns - ingress_ts;
                batch_lat_samples += 1;
            }
            out_results[i] = MessageResult::Consumed;
        }

        self.msg_count_window
            .fetch_add(count as u64, Ordering::Relaxed);
        self.bytes_window.fetch_add(batch_bytes, Ordering::Relaxed);
        self.total_bytes_cumulative
            .fetch_add(batch_bytes, Ordering::Relaxed);

        if batch_lat_samples > 0 {
            self.latency_sum_ns_window
                .fetch_add(batch_lat_ns, Ordering::Relaxed);
            self.latency_samples_window
                .fetch_add(batch_lat_samples, Ordering::Relaxed);
            self.latency_sum_ns_cumulative
                .fetch_add(batch_lat_ns, Ordering::Relaxed);
            self.latency_samples_cumulative
                .fetch_add(batch_lat_samples, Ordering::Relaxed);
        }

        let new_total = prev_total + count as u64;
        if self.target_count > 0 && prev_total < self.target_count && new_total >= self.target_count {
            self.print_final_summary();
        }
    }

    fn step(&self) -> StepAction {
        let mut last = self.last_window_report.lock().unwrap();
        let elapsed = last.elapsed();
        if elapsed.as_millis() >= self.report_interval_ms as u128 {
            let count = self.msg_count_window.swap(0, Ordering::Relaxed);
            let bytes = self.bytes_window.swap(0, Ordering::Relaxed);
            let samples = self.latency_samples_window.swap(0, Ordering::Relaxed);
            let lat_sum = self.latency_sum_ns_window.swap(0, Ordering::Relaxed);

            let secs = elapsed.as_secs_f64();
            let throughput = (count as f64) / secs;
            let bytes_per_sec = (bytes as f64) / secs;
            let avg_msg_bytes = if count > 0 {
                (bytes as f64) / (count as f64)
            } else {
                0.0
            };
            let avg_lat_ns = if samples > 0 {
                (lat_sum as f64) / (samples as f64)
            } else {
                0.0
            };

            info!(
                window_msgs = format_u64_grouped(count),
                avg_msg_size = format_bytes(avg_msg_bytes),
                rate_mps = format_f64_grouped(throughput, 1),
                bandwidth = format_bandwidth(bytes_per_sec),
                avg_latency = format_duration_ns(avg_lat_ns),
                "⚡ [PERF SINK WINDOW TELEMETRY]"
            );

            *last = Instant::now();
        }
        StepAction::RepeatEvery(Duration::from_millis(self.report_interval_ms))
    }
}

fn format_u64_grouped(value: u64) -> String {
    let s = value.to_string();
    let mut out = String::with_capacity(s.len() + s.len() / 3);
    for (i, ch) in s.chars().enumerate() {
        let remaining = s.len() - i;
        if i > 0 && remaining % 3 == 0 {
            out.push('\'');
        }
        out.push(ch);
    }
    out
}

fn format_f64_grouped(value: f64, decimals: usize) -> String {
    let formatted = format!("{:.*}", decimals, value);
    if let Some((int_part, frac_part)) = formatted.split_once('.') {
        let (sign, digits) = match int_part.strip_prefix('-') {
            Some(rest) => ("-", rest),
            None => ("", int_part),
        };
        let mut out = String::with_capacity(formatted.len() + digits.len() / 3);
        out.push_str(sign);
        for (i, ch) in digits.chars().enumerate() {
            let remaining = digits.len() - i;
            if i > 0 && remaining % 3 == 0 {
                out.push('\'');
            }
            out.push(ch);
        }
        out.push('.');
        out.push_str(frac_part);
        out
    } else {
        formatted
    }
}

fn format_bytes(bytes: f64) -> String {
    const KB: f64 = 1024.0;
    const MB: f64 = KB * 1024.0;
    const GB: f64 = MB * 1024.0;

    if bytes >= GB {
        format!("{} GiB", format_f64_grouped(bytes / GB, 2))
    } else if bytes >= MB {
        format!("{} MiB", format_f64_grouped(bytes / MB, 2))
    } else if bytes >= KB {
        format!("{} KiB", format_f64_grouped(bytes / KB, 2))
    } else {
        format!("{} B", format_u64_grouped(bytes.round() as u64))
    }
}

fn format_bandwidth(bytes_per_sec: f64) -> String {
    format!("{}/s", format_bytes(bytes_per_sec))
}

fn format_duration_ns(ns: f64) -> String {
    if ns >= 1_000_000_000.0 {
        format!("{} s", format_f64_grouped(ns / 1_000_000_000.0, 2))
    } else if ns >= 1_000_000.0 {
        format!("{} ms", format_f64_grouped(ns / 1_000_000.0, 2))
    } else if ns >= 1_000.0 {
        format!("{} µs", format_f64_grouped(ns / 1_000.0, 2))
    } else {
        format!("{} ns", format_u64_grouped(ns.round() as u64))
    }
}

impl PerfSinkHandler {
    fn print_final_summary(&self) {
        let total_time_secs = self
            .benchmark_start
            .get()
            .map(|t| t.elapsed().as_secs_f64())
            .unwrap_or(1.0);

        let total_msgs = self.total_received.load(Ordering::Relaxed);
        let total_bytes = self.total_bytes_cumulative.load(Ordering::Relaxed);
        let samples = self.latency_samples_cumulative.load(Ordering::Relaxed);
        let lat_sum = self.latency_sum_ns_cumulative.load(Ordering::Relaxed);

        let overall_rate = (total_msgs as f64) / total_time_secs;
        let overall_bytes_per_sec = (total_bytes as f64) / total_time_secs;
        let avg_msg_bytes = if total_msgs > 0 {
            (total_bytes as f64) / (total_msgs as f64)
        } else {
            0.0
        };
        let overall_avg_lat_ns = if samples > 0 {
            (lat_sum as f64) / (samples as f64)
        } else {
            0.0
        };

        eprintln!("\n=======================================================");
        eprintln!("🏁 [DEFINITIVE BENCHMARK SUMMARY]");
        eprintln!("Total Messages Processed: {}", format_u64_grouped(total_msgs));
        eprintln!("Total Data Transferred:   {}", format_bytes(total_bytes as f64));
        eprintln!("Avg Message Size:         {}", format_bytes(avg_msg_bytes));
        eprintln!("Total Wall-Clock Time:    {}", format_duration_ns(total_time_secs * 1e9));
        eprintln!("True Throughput:          {} msg/s", format_f64_grouped(overall_rate, 1));
        eprintln!("True Bandwidth:           {}", format_bandwidth(overall_bytes_per_sec));
        eprintln!("Overall Average Latency:  {}", format_duration_ns(overall_avg_lat_ns));
        eprintln!("=======================================================\n");
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_human_readable_formatting() {
        assert_eq!(format_u64_grouped(0), "0");
        assert_eq!(format_u64_grouped(999), "999");
        assert_eq!(format_u64_grouped(10_000), "10'000");
        assert_eq!(format_u64_grouped(1_234_567), "1'234'567");
        assert_eq!(format_f64_grouped(344_786.0, 1), "344'786.0");
        assert_eq!(format_bytes(60.0), "60 B");
        assert_eq!(format_bytes(6900.0), "6.74 KiB");
        assert_eq!(format_bytes(2.5 * 1024.0 * 1024.0), "2.50 MiB");
        assert_eq!(format_bandwidth(32.88 * 1024.0 * 1024.0), "32.88 MiB/s");
        assert_eq!(format_duration_ns(450.0), "450 ns");
        assert_eq!(format_duration_ns(145_200.0), "145.20 µs");
        assert_eq!(format_duration_ns(12_652_000.0), "12.65 ms");
        assert_eq!(format_duration_ns(1_500_000_000.0), "1.50 s");
    }
}
