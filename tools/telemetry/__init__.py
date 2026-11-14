"""Telemetry package for proxyctl."""
from .collector import TelemetryCollector, run_collector

__all__ = ["TelemetryCollector", "run_collector"]
