//! Shared Memory (SHM) Ring Buffer Transport Backend for Proxy.

pub mod backend;
pub mod ring_buffer;

pub use backend::ShmBackend;
pub use ring_buffer::{ShmInputChannel, ShmOutputChannel, ShmRingBuffer};
