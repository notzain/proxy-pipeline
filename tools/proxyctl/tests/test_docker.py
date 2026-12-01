"""Tests for proxyctl docker generate/up/down command."""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

TOOLS_DIR = Path(__file__).resolve().parent.parent.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from proxyctl.commands.docker import (  # noqa: E402
    CONTAINER_IPC_DIR,
    CONTAINER_SHM_DIR,
    ELF_MAGIC,
    generate_docker_bundle,
    is_elf_binary,
    render_compose_yaml,
)


REPO_ROOT = Path(__file__).resolve().parent.parent.parent.parent


class DockerGenerateTests(unittest.TestCase):
    def _create_fake_bins(self, bin_dir: Path, names: list[str], magic: bytes = ELF_MAGIC) -> None:
        bin_dir.mkdir(parents=True, exist_ok=True)
        for name in names:
            (bin_dir / name).write_bytes(magic + b"\x02\x01\x01\x00" * 4)

    def test_is_elf_binary_detects_elf_and_rejects_macho(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            elf_bin = tmp_path / "elf_bin"
            macho_bin = tmp_path / "macho_bin"
            elf_bin.write_bytes(ELF_MAGIC + b"\x00" * 16)
            macho_bin.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 16)

            self.assertTrue(is_elf_binary(elf_bin))
            self.assertFalse(is_elf_binary(macho_bin))

    def test_allows_non_elf_binaries_when_generating_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            self._create_fake_bins(
                bin_dir,
                ["dummy_send_socket", "dummy_receive_socket"],
                magic=b"\xcf\xfa\xed\xfe",
            )
            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_socket_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=tmp_path / "out",
                bin_dir=bin_dir,
            )
            self.assertTrue(res.compose_file.is_file())

    def test_socket_chain_rewrites_hosts_exposes_ports_and_generates_compose(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            out_dir = tmp_path / "out"
            self._create_fake_bins(bin_dir, ["dummy_send_socket", "dummy_receive_socket"])

            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_socket_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=out_dir,
                bin_dir=bin_dir,
                base_image="ubuntu:22.04",
            )

            self.assertTrue(res.compose_file.is_file())
            self.assertIsNotNone(res.dockerfile)
            self.assertIn("FROM ubuntu:22.04", res.dockerfile.read_text(encoding="utf-8"))
            self.assertTrue((out_dir / "bin" / "dummy_send_socket").is_file())
            self.assertTrue((out_dir / "bin" / "dummy_receive_socket").is_file())

            sender_cfg = json.loads(res.config_files["sender_udp"].read_text(encoding="utf-8"))
            receiver_cfg = json.loads(res.config_files["receiver_udp"].read_text(encoding="utf-8"))

            self.assertEqual(sender_cfg["channel"]["udp_data_link"]["dest_host"], "receiver_udp")
            self.assertEqual(receiver_cfg["channel"]["udp_data_link"]["host"], "0.0.0.0")

            compose_text = res.compose_file.read_text(encoding="utf-8")
            self.assertIn("sender_udp:", compose_text)
            self.assertIn("receiver_udp:", compose_text)
            self.assertIn("TARGET: dummy_send_socket", compose_text)
            self.assertIn("TARGET: dummy_receive_socket", compose_text)
            self.assertIn('"9123/udp"', compose_text)
            self.assertIn('restart: "on-failure"', compose_text)
            self.assertNotIn("depends_on:", compose_text)

    def test_file_chain_maps_ipc_volume(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            out_dir = tmp_path / "out"
            self._create_fake_bins(
                bin_dir,
                ["dummy_send_file", "split_handler_file", "dummy_receive_file", "print_handler_file"],
            )

            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_file_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=out_dir,
                bin_dir=bin_dir,
            )

            splitter_cfg = json.loads(res.config_files["splitter_1"].read_text(encoding="utf-8"))
            self.assertEqual(
                splitter_cfg["channel"]["file_ingress_pipe"]["path"],
                f"{CONTAINER_IPC_DIR}/file_ingress_pipe",
            )

            compose_text = res.compose_file.read_text(encoding="utf-8")
            self.assertIn("proxy_ipc:", compose_text)
            self.assertIn(f'"proxy_ipc:{CONTAINER_IPC_DIR}"', compose_text)

    def test_shm_chain_uses_dev_shm_and_shared_ipc_namespace(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            out_dir = tmp_path / "out"
            self._create_fake_bins(
                bin_dir,
                ["dummy_send_shm", "xml_verification_handler_shm", "print_handler_shm"],
            )

            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_shm_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=out_dir,
                bin_dir=bin_dir,
            )

            self.assertTrue(any("single host only" in w for w in res.warnings))
            sender_cfg = json.loads(res.config_files["order_sender"].read_text(encoding="utf-8"))
            self.assertEqual(
                sender_cfg["channel"]["orders_raw"]["path"],
                f"{CONTAINER_SHM_DIR}/proxy_shm_orders_raw.dat",
            )

            compose_text = res.compose_file.read_text(encoding="utf-8")
            self.assertIn(f"proxy_shm:{CONTAINER_SHM_DIR}", compose_text)
            self.assertIn("type: tmpfs", compose_text)
            self.assertIn("device: tmpfs", compose_text)
            self.assertNotIn("ipc: shareable", compose_text)
            self.assertNotIn("proxy_ipc:", compose_text)

    def test_shm_full_proxy_chain_exposes_ingress_port_and_egress_gateway(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            out_dir = tmp_path / "out"
            self._create_fake_bins(
                bin_dir,
                ["udp_ingress_handler_shm", "xml_verification_handler_shm", "udp_egress_handler_shm"],
            )

            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_shm_full_proxy_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=out_dir,
                bin_dir=bin_dir,
            )

            ingress_cfg = json.loads(res.config_files["network_ingress"].read_text(encoding="utf-8"))
            self.assertEqual(ingress_cfg["ingress"]["host"], "0.0.0.0")
            compose_text = res.compose_file.read_text(encoding="utf-8")
            self.assertIn("ports:", compose_text)

    def test_udp_forward_chain_rewrites_egress_to_bridge_gateway(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            out_dir = tmp_path / "out"
            self._create_fake_bins(
                bin_dir,
                ["udp_ingress_handler_shm", "print_handler_shm", "udp_egress_handler_shm"],
            )

            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_udp_forward_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=out_dir,
                bin_dir=bin_dir,
            )

            egress_cfg = json.loads(res.config_files["udp_egress"].read_text(encoding="utf-8"))
            self.assertEqual(egress_cfg["egress"]["dest_host"], "host.docker.internal")
            compose_text = res.compose_file.read_text(encoding="utf-8")
            self.assertIn('"host.docker.internal:host-gateway"', compose_text)

    def test_rejects_inproc_and_sim_backends(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            for backend in ("inproc", "sim"):
                chain_file = tmp_path / f"{backend}.toml"
                chain_file.write_text(
                    f'backend = "{backend}"\n[[handlers]]\nname = "p1"\ntype = "print_handler"\n',
                    encoding="utf-8",
                )
                with self.assertRaises(ValueError):
                    generate_docker_bundle(
                        chain_path=chain_file,
                        repo_root=REPO_ROOT,
                        out_dir=tmp_path / f"out_{backend}",
                        build_in_docker=True,
                    )

    def test_build_in_docker_skips_host_binaries(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "out"
            res = generate_docker_bundle(
                chain_path=REPO_ROOT / "chains" / "example_socket_chain.toml",
                repo_root=REPO_ROOT,
                out_dir=out_dir,
                build_in_docker=True,
            )
            self.assertIsNone(res.dockerfile)
            compose_text = res.compose_file.read_text(encoding="utf-8")
            self.assertIn(f"context: {REPO_ROOT.resolve()}", compose_text)

    def test_render_compose_yaml_quotes_port_strings(self) -> None:
        rendered = render_compose_yaml({"services": {"gw": {"ports": ["9001:9001/tcp"]}}})
        self.assertIn('"9001:9001/tcp"', rendered)


if __name__ == "__main__":
    unittest.main()
