use proxy_core::backend::Backend;
use proxy_core::config::Config;
use proxy_core::envelope::MessageView;
use proxy_core::error::ProxyError;
use proxy_core::handler::{ConfigurableHandler, Handler};
use proxy_core::result::MessageResult;
use proxy_core::traits::{HandlerProtocol, HandlerRole};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use tracing::info;

/// High-performance sink measuring throughput (msg/s), bandwidth (MB/s), and latency.
pub struct PerfSinkHandler {
    // Cumulative metrics across entire benchmark run
    total_received: AtomicU64,
    total_bytes_cumulative: AtomicU64,
    latency_sum_ns_cumulative: AtomicU64,
    latency_samples_cumulative: AtomicU64,
    benchmark_start: Mutex<Option<Instant>>,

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
            benchmark_start: Mutex::new(None),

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
    fn from_config(config: &Config, _backend: &Arc<dyn Backend>) -> Result<Self, ProxyError> {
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
            let mut start_guard = self.benchmark_start.lock().unwrap();
            *start_guard = Some(Instant::now());
        }

        self.msg_count_window.fetch_add(1, Ordering::Relaxed);
        let len = message.len() as u64;
        self.bytes_window.fetch_add(len, Ordering::Relaxed);
        self.total_bytes_cumulative
            .fetch_add(len, Ordering::Relaxed);

        // Latency measurement from envelope ingress timestamp
        let now_ns = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos() as u64)
            .unwrap_or(0);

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
            let mut start_guard = self.benchmark_start.lock().unwrap();
            if start_guard.is_none() {
                *start_guard = Some(Instant::now());
            }
        }

        let now_ns = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos() as u64)
            .unwrap_or(0);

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

    fn step(&self) {
        let mut last = self.last_window_report.lock().unwrap();
        let elapsed = last.elapsed();
        if elapsed.as_millis() >= self.report_interval_ms as u128 {
            let count = self.msg_count_window.swap(0, Ordering::Relaxed);
            let bytes = self.bytes_window.swap(0, Ordering::Relaxed);
            let samples = self.latency_samples_window.swap(0, Ordering::Relaxed);
            let lat_sum = self.latency_sum_ns_window.swap(0, Ordering::Relaxed);

            let secs = elapsed.as_secs_f64();
            let throughput = (count as f64) / secs;
            let mb_sec = ((bytes as f64) / (1024.0 * 1024.0)) / secs;
            let avg_lat_us = if samples > 0 {
                (lat_sum as f64) / (samples as f64) / 1000.0
            } else {
                0.0
            };

            info!(
                window_msgs = count,
                rate_mps = format!("{:.1}", throughput),
                bandwidth_mb_s = format!("{:.2}", mb_sec),
                avg_latency_us = format!("{:.2}", avg_lat_us),
                "⚡ [PERF SINK WINDOW TELEMETRY]"
            );

            *last = Instant::now();
        }
    }
}

impl PerfSinkHandler {
    fn print_final_summary(&self) {
        let start_time = self.benchmark_start.lock().unwrap();
        let total_time_secs = start_time.map(|t| t.elapsed().as_secs_f64()).unwrap_or(1.0);

        let total_msgs = self.total_received.load(Ordering::Relaxed);
        let total_bytes = self.total_bytes_cumulative.load(Ordering::Relaxed);
        let samples = self.latency_samples_cumulative.load(Ordering::Relaxed);
        let lat_sum = self.latency_sum_ns_cumulative.load(Ordering::Relaxed);

        let overall_rate = (total_msgs as f64) / total_time_secs;
        let overall_mb_s = ((total_bytes as f64) / (1024.0 * 1024.0)) / total_time_secs;
        let overall_avg_lat_us = if samples > 0 {
            (lat_sum as f64) / (samples as f64) / 1000.0
        } else {
            0.0
        };

        eprintln!("\n=======================================================");
        eprintln!("🏁 [DEFINITIVE BENCHMARK SUMMARY]");
        eprintln!("Total Messages Processed: {}", total_msgs);
        eprintln!("Total Wall-Clock Time:    {:.4} s", total_time_secs);
        eprintln!("True Throughput:          {:.1} msg/s", overall_rate);
        eprintln!("True Bandwidth:           {:.2} MB/s", overall_mb_s);
        eprintln!("Overall Average Latency:  {:.2} µs", overall_avg_lat_us);
        eprintln!("=======================================================\n");
    }
}
