use crate::backend::Backend;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::config::Config;
use crate::envelope::MessageView;
use crate::error::ProxyError;
use crate::frame::IngressFrame;
use crate::handler::{DispatchMetrics, Handler};
use crate::result::MessageResult;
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
        metrics: &DispatchMetrics,
    ) {
        let _guard = self.lock.lock().unwrap();
        self.inner
            .process_frames(channel_name, frames, valid_indices, reject_channel, metrics);
    }

    fn step(&self) {
        let _guard = self.lock.lock().unwrap();
        self.inner.step();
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

        let mut runner = Self {
            config,
            backend,
            strategy,
            serialize_handler_access,
            input_channels: Vec::new(),
            output_channels: Vec::new(),
            reject_channel: None,
            running: Arc::new(AtomicBool::new(true)),
        };

        runner.setup_signals()?;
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

    /// Transfers ownership of the pre-bound output channels to the handler.
    pub fn take_output_channels(&mut self) -> Vec<Box<dyn OutputChannel>> {
        std::mem::take(&mut self.output_channels)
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
        let running = self.running;

        thread::spawn(move || strategy.execute(inputs, dlq, wrapped, running))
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

        self.strategy
            .execute(inputs, dlq, wrapped, self.running.clone())?;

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
