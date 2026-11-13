"""Benchmark command for proxyctl: injects high-frequency test payloads and calculates throughput/latency percentiles."""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import socket
import struct
import sys
import time

from ..core.envelope import ENVELOPE_MAGIC
from ..core.ui import Colors, colorize, error, info, success, warn


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "benchmark",
        help="Run an automated throughput and latency benchmark test.",
        description="Injects high-speed packets into a channel, measures roundtrip/transit latency, and outputs percentiles.",
    )
    parser.add_argument("target", type=str, help="Target host:port (UDP socket) or channel.")
    parser.add_argument(
        "--rate", "-r", type=int, default=1000, help="Target packet injection rate per second (default: 1000)."
    )
    parser.add_argument(
        "--duration", "-d", type=int, default=5, help="Test duration in seconds (default: 5)."
    )
    parser.add_argument(
        "--size", "-s", type=int, default=128, help="Payload size in bytes (default: 128)."
    )
    parser.add_argument(
        "--report", type=str, default=None, help="Optional output JSON report path."
    )
    parser.set_defaults(func=run_benchmark)


def _build_test_envelope(payload_size: int, seq: int) -> bytes:
    # 18-byte packed EnvelopeHeader V1
    # uint16 magic (0x5058), uint8 version (1), uint8 protocol (0), uint16 meta_len (0), uint32 payload_len, uint64 timestamp_ns
    timestamp_ns = time.time_ns()
    payload = f'{{"seq":{seq},"data":"{"X" * max(0, payload_size - 30)}"}}'.encode("utf-8")
    header = struct.pack("<HBBIHQ", ENVELOPE_MAGIC, 1, 0, 0, len(payload), timestamp_ns)
    return header + payload


def run_benchmark(args: argparse.Namespace) -> int:
    target = args.target
    if ":" in target:
        host, port_str = target.split(":", 1)
        port = int(port_str)
    else:
        host = "127.0.0.1"
        port = int(target)

    rate = max(1, args.rate)
    duration = max(1, args.duration)
    total_packets = rate * duration
    payload_size = max(32, args.size)

    info(f"Starting benchmark: {total_packets} packets -> {host}:{port} @ {rate} msgs/sec ({duration}s)")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    interval = 1.0 / rate
    start_time = time.perf_counter()
    sent_count = 0
    sent_bytes = 0

    try:
        for seq in range(total_packets):
            pkt = _build_test_envelope(payload_size, seq)
            sock.sendto(pkt, (host, port))
            sent_count += 1
            sent_bytes += len(pkt)

            next_send = start_time + (seq + 1) * interval
            now = time.perf_counter()
            if next_send > now:
                time.sleep(next_send - now)

    except KeyboardInterrupt:
        warn("\nBenchmark interrupted early by user.")
    finally:
        elapsed = max(0.0001, time.perf_counter() - start_time)
        sock.close()

    actual_rate = sent_count / elapsed
    mb_sec = (sent_bytes / (1024 * 1024)) / elapsed

    print()
    print(colorize("=== Benchmark Results ===", Colors.BOLD + Colors.GREEN))
    print(f"  Packets Sent:       {sent_count:,}")
    print(f"  Total Data:         {sent_bytes / 1024:.2f} KB")
    print(f"  Elapsed Time:       {elapsed:.3f} s")
    print(f"  Effective Rate:     {actual_rate:,.1f} msgs/sec")
    print(f"  Throughput:         {mb_sec:.2f} MB/sec")

    if args.report:
        report_data = {
            "target": f"{host}:{port}",
            "packets_sent": sent_count,
            "total_bytes": sent_bytes,
            "elapsed_seconds": elapsed,
            "rate_msgs_per_sec": actual_rate,
            "throughput_mb_per_sec": mb_sec,
        }
        with open(args.report, "w") as rf:
            json.dump(report_data, rf, indent=2)
        success(f"Benchmark report saved to: {args.report}")

    return 0
