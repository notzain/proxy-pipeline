//! Telemetry helpers and StatsD UDP exporter.
//!
//! Metrics are emitted through the standard `metrics` facade crate (`metrics::counter!`,
//! `metrics::histogram!`, `metrics::gauge!`). When configured in `HandlerRunner` (via
//! `telemetry.statsd.*` / `telemetry.*` or `PROXY_TELEMETRY_HOST` / `PROXY_TELEMETRY_PORT`),
//! `StatsDExporter` installs itself as the global `metrics::Recorder` and periodically
//! flushes recorded metrics over UDP in StatsD wire format.

use crossbeam_channel::{bounded, Receiver, RecvTimeoutError, Sender};
use metrics::{
    Counter, CounterFn, Gauge, GaugeFn, Histogram, HistogramFn, Key, KeyName, Metadata, Recorder,
    SharedString, Unit,
};
use rustc_hash::FxHashMap;
use std::net::UdpSocket;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, RwLock};
use std::thread::{self, JoinHandle};
use std::time::Duration;
use tracing::{error, info, warn};

/// Helper to get current epoch nanoseconds.
#[inline]
pub fn now_epoch_ns() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as u64
}

struct AtomicCounter(AtomicU64);

impl CounterFn for AtomicCounter {
    fn increment(&self, value: u64) {
        self.0.fetch_add(value, Ordering::Relaxed);
    }

    fn absolute(&self, value: u64) {
        self.0.store(value, Ordering::Relaxed);
    }
}

struct AtomicGauge(AtomicU64);

impl AtomicGauge {
    fn new() -> Self {
        Self(AtomicU64::new(0.0f64.to_bits()))
    }

    fn load(&self) -> f64 {
        f64::from_bits(self.0.load(Ordering::Relaxed))
    }

    fn update_with(&self, f: impl Fn(f64) -> f64) {
        let mut cur = self.0.load(Ordering::Relaxed);
        loop {
            let next = f(f64::from_bits(cur)).to_bits();
            match self
                .0
                .compare_exchange_weak(cur, next, Ordering::Relaxed, Ordering::Relaxed)
            {
                Ok(_) => break,
                Err(actual) => cur = actual,
            }
        }
    }
}

impl GaugeFn for AtomicGauge {
    fn increment(&self, value: f64) {
        self.update_with(|cur| cur + value);
    }

    fn decrement(&self, value: f64) {
        self.update_with(|cur| cur - value);
    }

    fn set(&self, value: f64) {
        self.0.store(value.to_bits(), Ordering::Relaxed);
    }
}

struct AtomicHistogram {
    count: AtomicU64,
    sum_bits: AtomicU64,
}

impl AtomicHistogram {
    fn new() -> Self {
        Self {
            count: AtomicU64::new(0),
            sum_bits: AtomicU64::new(0.0f64.to_bits()),
        }
    }

    fn sum(&self) -> f64 {
        f64::from_bits(self.sum_bits.load(Ordering::Relaxed))
    }
}

impl HistogramFn for AtomicHistogram {
    fn record(&self, value: f64) {
        self.count.fetch_add(1, Ordering::Relaxed);
        let mut cur = self.sum_bits.load(Ordering::Relaxed);
        loop {
            let next = (f64::from_bits(cur) + value).to_bits();
            match self.sum_bits.compare_exchange_weak(
                cur,
                next,
                Ordering::Relaxed,
                Ordering::Relaxed,
            ) {
                Ok(_) => break,
                Err(actual) => cur = actual,
            }
        }
    }
}

#[derive(Default)]
struct StatsdStorage {
    counters: RwLock<FxHashMap<String, Arc<AtomicCounter>>>,
    gauges: RwLock<FxHashMap<String, Arc<AtomicGauge>>>,
    histograms: RwLock<FxHashMap<String, Arc<AtomicHistogram>>>,
}

impl StatsdStorage {
    fn get_or_insert_counter(&self, name: &str) -> Arc<AtomicCounter> {
        if let Some(c) = self.counters.read().unwrap().get(name) {
            return c.clone();
        }
        self.counters
            .write()
            .unwrap()
            .entry(name.to_string())
            .or_insert_with(|| Arc::new(AtomicCounter(AtomicU64::new(0))))
            .clone()
    }

    fn get_or_insert_gauge(&self, name: &str) -> Arc<AtomicGauge> {
        if let Some(g) = self.gauges.read().unwrap().get(name) {
            return g.clone();
        }
        self.gauges
            .write()
            .unwrap()
            .entry(name.to_string())
            .or_insert_with(|| Arc::new(AtomicGauge::new()))
            .clone()
    }

    fn get_or_insert_histogram(&self, name: &str) -> Arc<AtomicHistogram> {
        if let Some(h) = self.histograms.read().unwrap().get(name) {
            return h.clone();
        }
        self.histograms
            .write()
            .unwrap()
            .entry(name.to_string())
            .or_insert_with(|| Arc::new(AtomicHistogram::new()))
            .clone()
    }
}

/// `metrics::Recorder` backed by lock-free atomic storage for `StatsDExporter`.
#[derive(Clone)]
pub struct StatsdRecorder {
    storage: Arc<StatsdStorage>,
}

impl Recorder for StatsdRecorder {
    fn describe_counter(&self, _key: KeyName, _unit: Option<Unit>, _description: SharedString) {}
    fn describe_gauge(&self, _key: KeyName, _unit: Option<Unit>, _description: SharedString) {}
    fn describe_histogram(&self, _key: KeyName, _unit: Option<Unit>, _description: SharedString) {}

    fn register_counter(&self, key: &Key, _metadata: &Metadata<'_>) -> Counter {
        Counter::from_arc(self.storage.get_or_insert_counter(key.name()))
    }

    fn register_gauge(&self, key: &Key, _metadata: &Metadata<'_>) -> Gauge {
        Gauge::from_arc(self.storage.get_or_insert_gauge(key.name()))
    }

    fn register_histogram(&self, key: &Key, _metadata: &Metadata<'_>) -> Histogram {
        Histogram::from_arc(self.storage.get_or_insert_histogram(key.name()))
    }
}

/// Exporter sending telemetry metrics as StatsD UDP datagrams over the network.
///
/// Matches C++ `Core::Telemetry::StatsDExporter`.
pub struct StatsDExporter {
    prefix: String,
    socket: Arc<UdpSocket>,
    storage: Arc<StatsdStorage>,
    running: Arc<AtomicBool>,
    stop_tx: Option<Sender<()>>,
    worker: Option<JoinHandle<()>>,
}

impl StatsDExporter {
    /// Constructs and connects a UDP StatsD exporter to `host:port`.
    pub fn new(
        host: impl AsRef<str>,
        port: u16,
        prefix: impl Into<String>,
    ) -> std::io::Result<Self> {
        let socket = UdpSocket::bind("0.0.0.0:0")?;
        socket.connect((host.as_ref(), port))?;
        Ok(Self {
            prefix: prefix.into(),
            socket: Arc::new(socket),
            storage: Arc::new(StatsdStorage::default()),
            running: Arc::new(AtomicBool::new(false)),
            stop_tx: None,
            worker: None,
        })
    }

    /// Returns a `StatsdRecorder` handle sharing this exporter's metric storage.
    pub fn recorder(&self) -> StatsdRecorder {
        StatsdRecorder {
            storage: self.storage.clone(),
        }
    }

    /// Attempts to install this exporter as the global `metrics::Recorder`.
    /// Logs a warning if a global recorder was already installed.
    pub fn try_install_global(&self) {
        if let Err(e) = metrics::set_global_recorder(self.recorder()) {
            warn!(error = %e, "Global metrics recorder already installed; StatsD auto-scrape inactive");
        }
    }

    /// Starts the periodic UDP flush thread.
    pub fn start(&mut self, interval: Duration) {
        if self.running.swap(true, Ordering::SeqCst) {
            return;
        }

        let (tx, rx): (Sender<()>, Receiver<()>) = bounded(1);
        self.stop_tx = Some(tx);

        let socket = self.socket.clone();
        let storage = self.storage.clone();
        let prefix = self.prefix.clone();
        let running = self.running.clone();

        self.worker = Some(thread::spawn(move || {
            while running.load(Ordering::Relaxed) {
                match rx.recv_timeout(interval) {
                    Ok(()) | Err(RecvTimeoutError::Disconnected) => break,
                    Err(RecvTimeoutError::Timeout) => {
                        if running.load(Ordering::Relaxed) {
                            Self::flush_storage(&socket, &storage, &prefix);
                        }
                    }
                }
            }
        }));
    }

    /// Stops the periodic flush thread and waits for it to exit.
    pub fn stop(&mut self) {
        if !self.running.swap(false, Ordering::SeqCst) {
            return;
        }
        if let Some(tx) = self.stop_tx.take() {
            let _ = tx.try_send(());
        }
        if let Some(handle) = self.worker.take() {
            let _ = handle.join();
        }
    }

    /// Immediately serializes and transmits all recorded metrics over UDP.
    pub fn flush_now(&self) {
        Self::flush_storage(&self.socket, &self.storage, &self.prefix);
    }

    /// Sends a standalone counter metric directly to StatsD.
    pub fn send_count(&self, metric: &str, count: i64) {
        let msg = self.format_line(metric, &count.to_string(), "c");
        self.send_raw(&msg);
    }

    /// Sends a standalone gauge metric directly to StatsD.
    pub fn send_gauge(&self, metric: &str, value: i64) {
        let msg = self.format_line(metric, &value.to_string(), "g");
        self.send_raw(&msg);
    }

    /// Sends a standalone timing metric (in milliseconds) directly to StatsD.
    pub fn send_timing(&self, metric: &str, milliseconds: f64) {
        let val = format!("{:.3}", milliseconds);
        let msg = self.format_line(metric, &val, "ms");
        self.send_raw(&msg);
    }

    fn format_line(&self, metric: &str, val: &str, kind: &str) -> String {
        Self::format_prefixed_line(&self.prefix, metric, val, kind)
    }

    fn format_prefixed_line(prefix: &str, metric: &str, val: &str, kind: &str) -> String {
        if prefix.is_empty() {
            format!("{metric}:{val}|{kind}\n")
        } else {
            format!("{prefix}.{metric}:{val}|{kind}\n")
        }
    }

    fn send_raw(&self, payload: &str) {
        if !payload.is_empty() {
            let _ = self.socket.send(payload.as_bytes());
        }
    }

    fn flush_storage(socket: &UdpSocket, storage: &StatsdStorage, prefix: &str) {
        let mut batch = String::new();

        for (name, counter) in storage.counters.read().unwrap().iter() {
            let val = counter.0.load(Ordering::Relaxed);
            batch.push_str(&Self::format_prefixed_line(prefix, name, &val.to_string(), "c"));
        }

        for (name, gauge) in storage.gauges.read().unwrap().iter() {
            let val = gauge.load();
            batch.push_str(&Self::format_prefixed_line(prefix, name, &val.to_string(), "g"));
        }

        for (name, hist) in storage.histograms.read().unwrap().iter() {
            let count = hist.count.load(Ordering::Relaxed);
            let sum = hist.sum();
            batch.push_str(&Self::format_prefixed_line(
                prefix,
                &format!("{name}.sum"),
                &format!("{sum:.3}"),
                "ms",
            ));
            batch.push_str(&Self::format_prefixed_line(
                prefix,
                &format!("{name}.count"),
                &count.to_string(),
                "c",
            ));
        }

        if !batch.is_empty() {
            if let Err(e) = socket.send(batch.as_bytes()) {
                error!(error = %e, "Failed to send StatsD telemetry batch");
            }
        }
    }
}

impl Drop for StatsDExporter {
    fn drop(&mut self) {
        self.stop();
    }
}

/// Parses telemetry configuration (`telemetry.statsd.*` / `telemetry.*` or `PROXY_TELEMETRY_*` env)
/// and returns a started `StatsDExporter` if a target host is configured.
pub fn configure_statsd_from_config(config: &crate::config::Config) -> Option<StatsDExporter> {
    let mut host = config
        .get::<String>("telemetry.statsd.host")
        .or_else(|| config.get::<String>("telemetry.host"))
        .unwrap_or_default();
    let mut port = config
        .get::<u16>("telemetry.statsd.port")
        .or_else(|| config.get::<u16>("telemetry.port"))
        .unwrap_or(8125);
    let prefix = config
        .get::<String>("telemetry.prefix")
        .unwrap_or_else(|| "proxy".to_string());
    let interval_ms = config.get_or("telemetry.interval_ms", 1000u64);

    if host.is_empty() {
        if let Ok(env_host) = std::env::var("PROXY_TELEMETRY_HOST") {
            if !env_host.is_empty() {
                host = env_host;
                if let Ok(env_port) = std::env::var("PROXY_TELEMETRY_PORT") {
                    if let Ok(parsed) = env_port.parse::<u16>() {
                        port = parsed;
                    }
                }
            }
        }
    }

    if host.is_empty() {
        return None;
    }

    match StatsDExporter::new(&host, port, prefix.clone()) {
        Ok(mut exporter) => {
            info!(
                host = %host,
                port,
                prefix = %prefix,
                interval_ms,
                "StatsD exporter initialized"
            );
            exporter.try_install_global();
            exporter.start(Duration::from_millis(interval_ms.max(10)));
            Some(exporter)
        }
        Err(e) => {
            error!(host = %host, port, error = %e, "Failed to initialize StatsD exporter");
            None
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_statsd_exporter_udp_flush() {
        let receiver = UdpSocket::bind("127.0.0.1:0").unwrap();
        receiver
            .set_read_timeout(Some(Duration::from_secs(1)))
            .unwrap();
        let addr = receiver.local_addr().unwrap();

        let exporter = StatsDExporter::new("127.0.0.1", addr.port(), "proxy").unwrap();
        let recorder = exporter.recorder();

        metrics::with_local_recorder(&recorder, || {
            metrics::counter!("messages_ingress_total").increment(5);
            metrics::gauge!("active_workers").set(4.0);
            metrics::histogram!("processing_us").record(12.5);
        });

        exporter.flush_now();

        let mut buf = [0u8; 1024];
        let n = receiver.recv(&mut buf).unwrap();
        let text = std::str::from_utf8(&buf[..n]).unwrap();
        assert!(text.contains("proxy.messages_ingress_total:5|c\n"));
        assert!(text.contains("proxy.active_workers:4|g\n"));
        assert!(text.contains("proxy.processing_us.sum:12.500|ms\n"));
        assert!(text.contains("proxy.processing_us.count:1|c\n"));
    }
}
