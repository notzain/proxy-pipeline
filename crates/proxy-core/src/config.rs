use serde::de::DeserializeOwned;
use std::fs::File;
use std::path::Path;
use thiserror::Error;

#[derive(Error, Debug)]
pub enum ConfigError {
    #[error("Failed to read configuration file: {0}")]
    Io(#[from] std::io::Error),
    #[error("Failed to parse JSON configuration: {0}")]
    Json(#[from] serde_json::Error),
    #[error("Key not found: {0}")]
    NotFound(String),
}

/// Dynamic JSON-based configuration store matching `Core::Config::Configuration`.
#[derive(Debug, Clone, Default)]
pub struct Config {
    root: serde_json::Value,
}

impl Config {
    pub fn from_json_file<P: AsRef<Path>>(path: P) -> Result<Self, ConfigError> {
        let file = File::open(path)?;
        let root = serde_json::from_reader(file)?;
        Ok(Self { root })
    }

    pub fn from_value(root: serde_json::Value) -> Self {
        Self { root }
    }

    /// Fetches a value at a dot-separated path (e.g. "channel.input.path").
    pub fn get<T: DeserializeOwned>(&self, key: &str) -> Option<T> {
        let mut current = &self.root;
        for part in key.split('.') {
            current = match current {
                serde_json::Value::Object(map) => map.get(part)?,
                _ => return None,
            };
        }
        serde_json::from_value(current.clone()).ok()
    }

    /// Fetches a value or returns a default.
    pub fn get_or<T: DeserializeOwned>(&self, key: &str, default: T) -> T {
        self.get(key).unwrap_or(default)
    }

    pub fn raw(&self) -> &serde_json::Value {
        &self.root
    }
}
