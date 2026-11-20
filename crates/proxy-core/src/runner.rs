use crate::backend::Backend;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::config::Config;
use crate::handler::Handler;
use crate::threading::{
    DedicatedThreadStrategy, ExecutionStrategy, SequentialStrategy, ThreadPoolStrategy,
};
use std::env;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock, Weak};
use std::thread::{self, JoinHandle};
use tracing::info;

fn signal_registry() -> &'static Mutex<Vec<Weak<AtomicBool>>> {
    static REG: OnceLock<Mutex<Vec<Weak<AtomicBool>>>> = OnceLock::new();
    REG.get_or_init(|| Mutex::new(Vec::new()))
}

fn ensure_global_signal_handler() -> Result<(), Box<dyn std::error::Error>> {
    static INIT: OnceLock<Result<(), String>> = OnceLock::new();
    let res = INIT.get_or_init(|| {
        ctrlc::set_handler(move || {
            info!("Received shutdown signal (SIGINT / SIGTERM)");
            let mut flags = signal_registry().lock().unwrap();
            flags.retain(|weak| {
                if let Some(flag) = weak.upgrade() {
                    flag.store(false, Ordering::SeqCst);
                    true
                } else {
                    false
                }
            });
        })
        .map_err(|e| e.to_string())
    });
    res.clone().map_err(|e| std::io::Error::other(e).into())
}

/// Orchestrates configuration loading, channel binding, lifecycle signals, and execution strategies.
pub struct HandlerRunner {
    config: Config,
    backend: Arc<dyn Backend>,
    strategy: Box<dyn ExecutionStrategy>,
    input_channels: Vec<Box<dyn InputChannel>>,
    reject_channel: Option<Box<dyn OutputChannel>>,
    running: Arc<AtomicBool>,
}

impl HandlerRunner {
    pub fn new(backend: Arc<dyn Backend>) -> Result<Self, Box<dyn std::error::Error>> {
        let config = if let Some(config_path) = env::args().nth(1) {
            Config::from_json_file(&config_path)?
        } else {
            Config::from_json_file("proxy.conf").unwrap_or_default()
        };
        Self::with_config(backend, config)
    }

    pub fn with_config(
        backend: Arc<dyn Backend>,
        config: Config,
    ) -> Result<Self, Box<dyn std::error::Error>> {
        let serialize_handler_access = config.get_or("execution.serialize_handler_access", false);
        let model_name = config
            .get::<String>("execution.model")
            .or_else(|| config.get::<String>("execution_model"))
            .unwrap_or_else(|| "dedicated".to_string());

        let strategy: Box<dyn ExecutionStrategy> = match model_name.as_str() {
            "sequential" => Box::new(SequentialStrategy::default()),
            "thread_pool" | "pool" => {
                let workers = config
                    .get::<usize>("execution.pool_size")
                    .or_else(|| config.get::<usize>("execution.threads"))
                    .or_else(|| config.get::<usize>("execution.worker_threads"))
                    .unwrap_or(0);
                let cap = config.get_or("execution.queue_capacity", 4096);
                let strict_fifo = config.get_or("execution.strict_fifo", true);
                Box::new(ThreadPoolStrategy::with_options(
                    workers,
                    cap,
                    strict_fifo,
                    serialize_handler_access,
                ))
            }
            _ => Box::new(DedicatedThreadStrategy::new(serialize_handler_access)),
        };

        info!(
            strategy = strategy.name(),
            "Selected execution strategy from configuration"
        );

        let mut runner = Self {
            config,
            backend,
            strategy,
            input_channels: Vec::new(),
            reject_channel: None,
            running: Arc::new(AtomicBool::new(true)),
        };

        runner.setup_signals()?;
        runner.auto_bind_channels()?;
        Ok(runner)
    }

    fn setup_signals(&self) -> Result<(), Box<dyn std::error::Error>> {
        ensure_global_signal_handler()?;
        let mut flags = signal_registry().lock().unwrap();
        flags.retain(|w| w.strong_count() > 0);
        flags.push(Arc::downgrade(&self.running));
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

        if let Some(rej_name) = self.config.get::<String>("reject_channel").or_else(|| {
            self.config.get::<String>("handler.reject_channel")
        }) {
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

    /// Sets or overrides the execution strategy.
    pub fn set_strategy(&mut self, strategy: Box<dyn ExecutionStrategy>) {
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

    /// Executes the configured strategy asynchronously on a background thread.
    pub fn start_async(
        mut self,
        handler: Arc<dyn Handler>,
    ) -> JoinHandle<Result<(), String>> {
        let inputs = std::mem::take(&mut self.input_channels);
        let dlq = self.reject_channel.take();
        let strategy = self.strategy;
        let running = self.running;

        thread::spawn(move || {
            strategy
                .execute(inputs, dlq, handler, running)
                .map_err(|e| e.to_string())
        })
    }

    /// Executes the configured strategy dispatching received messages to the handler.
    pub fn run(mut self, handler: Arc<dyn Handler>) -> Result<(), Box<dyn std::error::Error>> {
        info!(
            strategy = self.strategy.name(),
            inputs = self.input_channels.len(),
            has_dlq = self.reject_channel.is_some(),
            "HandlerRunner event loop starting"
        );

        let inputs = std::mem::take(&mut self.input_channels);
        let dlq = self.reject_channel.take();

        self.strategy
            .execute(inputs, dlq, handler, self.running.clone())?;

        info!("HandlerRunner exiting cleanly");
        Ok(())
    }
}

/// Macro generating the standard dedicated main entrypoint for a handler linked to a specific backend.
#[macro_export]
macro_rules! run_handler {
    ($handler_ty:ty, $backend_ty:ty) => {
        fn main() -> Result<(), Box<dyn std::error::Error>> {
            $crate::init_default();
            let backend: std::sync::Arc<dyn $crate::backend::Backend> =
                std::sync::Arc::new(<$backend_ty>::default());
            let runner = $crate::HandlerRunner::new(backend.clone())?;
            let mut handler = <$handler_ty>::default();
            if let Err(e) = $crate::Handler::on_configure(&mut handler, runner.config(), &backend) {
                return Err(std::io::Error::other(e).into());
            }
            runner.run(std::sync::Arc::new(handler))?;
            Ok(())
        }
    };
}
