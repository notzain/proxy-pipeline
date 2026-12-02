use crate::backend::{Backend, MessageResultObserver};
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::config::Config;
use crate::envelope::MessageView;
use crate::error::ProxyError;
use crate::frame::IngressFrame;
use crate::handler::{DispatchMetrics, Handler};
use crate::result::MessageResult;
use crate::telemetry::{configure_statsd_from_config, StatsDExporter};
use crate::threading::{
    DedicatedThreadStrategy, ExecutionStrategy, SequentialStrategy, ThreadPoolStrategy,
};
use crate::traits::{HandlerProtocol, HandlerRole};
use clap::Parser;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use tracing::info;

#[derive(Parser, Debug)]
#[command(about = "Proxy handler runner")]
struct RunnerCli {
    /// Path to JSON configuration file (defaults to proxy.conf if present)
    config: Option<PathBuf>,
}

/// Adapter that serializes all `Handler` invocations via a `Mutex<()>` when
/// `execution.serialize_handler_access` is enabled.
struct SerializedHandler {
    inner: Arc<dyn Handler>,
    lock: Mutex<()>,
}

impl Handler for SerializedHandler {
    fn role(&self) -> HandlerRole {
        self.inner.role()
    }

    fn protocol(&self) -> HandlerProtocol {
        self.inner.protocol()
    }

    fn on_message_received(&self, channel_name: &str, message: &MessageView<'_>) -> MessageResult {
        let _guard = self.lock.lock().unwrap();
        self.inner.on_message_received(channel_name, message)
    }

    fn on_batch_received(
        &self,
        channel_name: &str,
        messages: &[MessageView<'_>],
        out_results: &mut [MessageResult],
    ) {
        let _guard = self.lock.lock().unwrap();
        self.inner
            .on_batch_received(channel_name, messages, out_results);
    }

    fn process_frames(
        &self,
        channel_name: &str,
        frames: &mut [IngressFrame],
        valid_indices: &[usize],
        reject_channel: Option<&dyn OutputChannel>,
        observer: Option<&dyn MessageResultObserver>,
        metrics: &DispatchMetrics,
    ) {
        let _guard = self.lock.lock().unwrap();
        self.inner.process_frames(
            channel_name,
            frames,
            valid_indices,
            reject_channel,
            observer,
            metrics,
        );
    }

    fn step(&self) -> crate::handler::StepAction {
        let _guard = self.lock.lock().unwrap();
        self.inner.step()
    }
}

/// Orchestrates configuration loading, channel binding, lifecycle signals, and execution strategies.
pub struct HandlerRunner {
    config: Config,
    backend: Arc<dyn Backend>,
    strategy: ExecutionStrategy,
    serialize_handler_access: bool,
    input_channels: Vec<Box<dyn InputChannel>>,
    output_channels: Vec<Box<dyn OutputChannel>>,
    reject_channel: Option<Box<dyn OutputChannel>>,
    _telemetry_exporter: Option<StatsDExporter>,
    running: Arc<AtomicBool>,
}

impl HandlerRunner {
    pub fn new(backend: Arc<dyn Backend>) -> Result<Self, ProxyError> {
        let cli = RunnerCli::parse();
        let config = if let Some(config_path) = cli.config {
            Config::from_json_file(config_path)?
        } else {
            Config::from_json_file("proxy.conf").unwrap_or_default()
        };
        Self::with_config(backend, config)
    }

    pub fn with_config(backend: Arc<dyn Backend>, config: Config) -> Result<Self, ProxyError> {
        let serialize_handler_access = config.get_or("execution.serialize_handler_access", false);
        let model_name = config
            .get::<String>("execution.model")
            .or_else(|| config.get::<String>("execution_model"))
            .unwrap_or_else(|| "dedicated".to_string());

        let strategy = match model_name.as_str() {
            "sequential" => ExecutionStrategy::Sequential(SequentialStrategy::default()),
            "thread_pool" | "pool" => {
                let workers = config
                    .get::<usize>("execution.pool_size")
                    .or_else(|| config.get::<usize>("execution.threads"))
                    .or_else(|| config.get::<usize>("execution.worker_threads"))
                    .unwrap_or(0);
                let cap = config.get_or("execution.queue_capacity", 4096);
                let strict_fifo = config.get_or("execution.strict_fifo", true);
                ExecutionStrategy::ThreadPool(ThreadPoolStrategy::with_options(
                    workers,
                    cap,
                    strict_fifo,
                ))
            }
            _ => ExecutionStrategy::Dedicated(DedicatedThreadStrategy::default()),
        };

        info!(
            strategy = strategy.name(),
            "Selected execution strategy from configuration"
        );

        let telemetry_exporter = configure_statsd_from_config(&config);

        let mut runner = Self {
            config,
            backend,
            strategy,
            serialize_handler_access,
            input_channels: Vec::new(),
            output_channels: Vec::new(),
            reject_channel: None,
            _telemetry_exporter: telemetry_exporter,
            running: Arc::new(AtomicBool::new(true)),
        };

        runner.setup_signals()?;
        runner.backend.configure(&runner.config)?;
        runner.auto_bind_channels()?;
        Ok(runner)
    }

    fn setup_signals(&self) -> Result<(), ProxyError> {
        for sig in [signal_hook::consts::SIGINT, signal_hook::consts::SIGTERM] {
            let flag = self.running.clone();
            // Safety: `AtomicBool::store` is lock-free and async-signal-safe.
            unsafe {
                signal_hook::low_level::register(sig, move || {
                    flag.store(false, Ordering::SeqCst);
                })
            }
            .map_err(|e| ProxyError::Signal(e.to_string()))?;
        }
        Ok(())
    }

    fn auto_bind_channels(&mut self) -> Result<(), ChannelError> {
        let inputs: Vec<String> = self
            .config
            .get::<Vec<String>>("input_channels")
            .or_else(|| {
                self.config
                    .get::<String>("handler.input_channel")
                    .map(|s| vec![s])
            })
            .unwrap_or_default();

        for name in inputs {
            info!(backend = %self.backend.name(), channel = %name, "Binding input channel");
            let channel = self.backend.create_input_channel(&name, &self.config)?;
            self.input_channels.push(channel);
        }

        let outputs: Vec<String> = self
            .config
            .get::<Vec<String>>("output_channels")
            .or_else(|| {
                self.config
                    .get::<String>("handler.output_channel")
                    .map(|s| vec![s])
            })
            .unwrap_or_default();

        for name in outputs {
            info!(backend = %self.backend.name(), channel = %name, "Binding output channel");
            let channel = self.backend.create_output_channel(&name, &self.config)?;
            self.output_channels.push(channel);
        }

        if let Some(rej_name) = self
            .config
            .get::<String>("reject_channel")
            .or_else(|| self.config.get::<String>("handler.reject_channel"))
        {
            info!(backend = %self.backend.name(), channel = %rej_name, "Binding reject / DLQ channel");
            let channel = self.backend.create_output_channel(&rej_name, &self.config)?;
            self.reject_channel = Some(channel);
        }

        Ok(())
    }

    pub fn config(&self) -> &Config {
        &self.config
    }

    pub fn backend(&self) -> &Arc<dyn Backend> {
        &self.backend
    }

    /// Waits for all bound output channels to become ready (up to `channel.ready_timeout_ms`,
    /// default 2000 ms) using a single shared deadline, then transfers ownership to the handler.
    pub fn take_output_channels(&mut self) -> Vec<Box<dyn OutputChannel>> {
        self.wait_for_output_channels_ready();
        std::mem::take(&mut self.output_channels)
    }

    fn wait_for_output_channels_ready(&self) {
        if self.output_channels.is_empty() {
            return;
        }
        let timeout_ms: u64 = self.config.get_or("channel.ready_timeout_ms", 2000);
        if timeout_ms == 0 {
            return;
        }
        if self.output_channels.iter().all(|ch| ch.is_ready()) {
            return;
        }

        let deadline = std::time::Instant::now() + std::time::Duration::from_millis(timeout_ms);
        let poll_interval = std::time::Duration::from_millis(5);
        while self.running.load(Ordering::Relaxed) {
            let now = std::time::Instant::now();
            if now >= deadline {
                break;
            }
            let remaining = deadline - now;
            std::thread::sleep(poll_interval.min(remaining));
            if self.output_channels.iter().all(|ch| ch.is_ready()) {
                return;
            }
        }

        for ch in &self.output_channels {
            if !ch.is_ready() {
                tracing::warn!(
                    channel = %ch.name(),
                    timeout_ms,
                    "Output channel not ready after timeout; starting anyway"
                );
            }
        }
    }

    /// Sets or overrides the execution strategy.
    pub fn set_strategy(&mut self, strategy: ExecutionStrategy) {
        self.strategy = strategy;
    }

    /// Returns a handle to the runner's shutdown flag (`false` triggers exit).
    pub fn running_flag(&self) -> Arc<AtomicBool> {
        self.running.clone()
    }

    /// Signals the runner's execution strategy to stop cleanly.
    pub fn stop(&self) {
        self.running.store(false, Ordering::SeqCst);
    }

    fn wrap_handler(&self, handler: Arc<dyn Handler>) -> Arc<dyn Handler> {
        if self.serialize_handler_access {
            Arc::new(SerializedHandler {
                inner: handler,
                lock: Mutex::new(()),
            })
        } else {
            handler
        }
    }

    /// Executes the configured strategy asynchronously on a background thread.
    pub fn start_async(mut self, handler: Arc<dyn Handler>) -> JoinHandle<Result<(), ProxyError>> {
        let wrapped = self.wrap_handler(handler);
        let inputs = std::mem::take(&mut self.input_channels);
        let dlq = self.reject_channel.take();
        let strategy = self.strategy;
        let observer = self.backend.result_observer();
        let running = self.running;

        let handle =
            thread::spawn(move || strategy.execute(inputs, dlq, wrapped, observer, running));
        self.backend.on_handler_started();
        handle
    }

    /// Executes the configured strategy dispatching received messages to the handler.
    pub fn run(mut self, handler: Arc<dyn Handler>) -> Result<(), ProxyError> {
        info!(
            strategy = self.strategy.name(),
            inputs = self.input_channels.len(),
            has_dlq = self.reject_channel.is_some(),
            "HandlerRunner event loop starting"
        );

        let wrapped = self.wrap_handler(handler);
        let inputs = std::mem::take(&mut self.input_channels);
        let dlq = self.reject_channel.take();
        let observer = self.backend.result_observer();

        self.backend.on_handler_started();
        self.strategy
            .execute(inputs, dlq, wrapped, observer, self.running.clone())?;

        info!("HandlerRunner exiting cleanly");
        Ok(())
    }
}

/// Macro generating the standard dedicated main entrypoint for a handler linked to a specific backend.
#[macro_export]
macro_rules! run_handler {
    ($handler_ty:ty, $backend_ty:ty) => {
        fn main() -> Result<(), $crate::ProxyError> {
            $crate::init_default();
            let backend: std::sync::Arc<dyn $crate::backend::Backend> =
                std::sync::Arc::new(<$backend_ty>::default());
            let mut runner = $crate::HandlerRunner::new(backend)?;
            let outputs = runner.take_output_channels();
            let handler =
                <$handler_ty as $crate::ConfigurableHandler>::from_config(runner.config(), outputs)?;
            runner.run(std::sync::Arc::new(handler))?;
            Ok(())
        }
    };
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::envelope::PayloadFormat;
    use crate::lease::Lease;
    use crate::result::DropError;
    use std::sync::atomic::AtomicUsize;

    struct TrackingObserver {
        results_seen: AtomicUsize,
    }

    impl MessageResultObserver for TrackingObserver {
        fn on_message_result(
            &self,
            input_channel: &str,
            raw_message: &[u8],
            result: &MessageResult,
        ) {
            assert_eq!(input_channel, "in0");
            assert_eq!(raw_message, b"hello");
            assert_eq!(*result, MessageResult::Dropped(DropError::VALIDATION_FAILED));
            self.results_seen.fetch_add(1, Ordering::SeqCst);
        }
    }

    struct TrackingBackend {
        configured: AtomicBool,
        started: AtomicBool,
        observer: Arc<TrackingObserver>,
        running_flag: Mutex<Option<Arc<AtomicBool>>>,
    }

    impl TrackingBackend {
        fn new() -> Self {
            Self {
                configured: AtomicBool::new(false),
                started: AtomicBool::new(false),
                observer: Arc::new(TrackingObserver {
                    results_seen: AtomicUsize::new(0),
                }),
                running_flag: Mutex::new(None),
            }
        }
    }

    struct OneShotInput {
        sent: bool,
        running: Arc<AtomicBool>,
    }

    impl InputChannel for OneShotInput {
        fn name(&self) -> &str {
            "in0"
        }

        fn receive_batch(
            &mut self,
            frames: &mut [IngressFrame],
            _timeout: Option<std::time::Duration>,
        ) -> Result<usize, ChannelError> {
            if self.sent || frames.is_empty() {
                self.running.store(false, Ordering::SeqCst);
                return Err(ChannelError::Timeout);
            }
            self.sent = true;
            frames[0].assign_static(b"hello", Lease::empty(), PayloadFormat::Raw);
            Ok(1)
        }
    }

    impl Backend for TrackingBackend {
        fn name(&self) -> &str {
            "tracking"
        }

        fn configure(&self, _config: &Config) -> Result<(), ChannelError> {
            self.configured.store(true, Ordering::SeqCst);
            Ok(())
        }

        fn create_input_channel(
            &self,
            _name: &str,
            _config: &Config,
        ) -> Result<Box<dyn InputChannel>, ChannelError> {
            let running = self.running_flag.lock().unwrap().clone().unwrap();
            Ok(Box::new(OneShotInput {
                sent: false,
                running,
            }))
        }

        fn create_output_channel(
            &self,
            _name: &str,
            _config: &Config,
        ) -> Result<Box<dyn OutputChannel>, ChannelError> {
            unreachable!()
        }

        fn on_handler_started(&self) {
            self.started.store(true, Ordering::SeqCst);
        }

        fn result_observer(&self) -> Option<Arc<dyn MessageResultObserver>> {
            Some(self.observer.clone())
        }
    }

    struct RejectingHandler;
    impl Handler for RejectingHandler {
        fn on_message_received(
            &self,
            _channel_name: &str,
            _message: &MessageView<'_>,
        ) -> MessageResult {
            MessageResult::Dropped(DropError::VALIDATION_FAILED)
        }
    }

    #[test]
    fn test_backend_lifecycle_and_result_hooks() {
        let backend = Arc::new(TrackingBackend::new());
        let config = Config::from_value(serde_json::json!({
            "execution": { "model": "sequential" }
        }));

        let runner = HandlerRunner::with_config(backend.clone(), config).unwrap();
        assert!(backend.configured.load(Ordering::SeqCst));
        let flag = runner.running_flag();
        let input = Box::new(OneShotInput {
            sent: false,
            running: flag,
        });
        let strategy = ExecutionStrategy::Sequential(SequentialStrategy::default());
        backend.on_handler_started();
        strategy
            .execute(
                vec![input],
                None,
                Arc::new(RejectingHandler),
                backend.result_observer(),
                runner.running_flag(),
            )
            .unwrap();

        assert!(backend.started.load(Ordering::SeqCst));
        assert_eq!(backend.observer.results_seen.load(Ordering::SeqCst), 1);
    }
}
