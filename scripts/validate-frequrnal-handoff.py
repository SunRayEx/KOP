#!/usr/bin/env python3
"""Validate the stable Frequrnal <-> KOP system-space handoff contract."""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_FREQURNAL_NAME = "Frequrnal-Base"
EXPECTED_CONTRACT = "frequrnal.kop.system-service"
EXPECTED_MAGIC = "FRKP"
EXPECTED_VERSION = {"major": 1, "minor": 0}
EXPECTED_CAPABILITIES = {
    "contract_probe",
    "service_boundary",
    "stable_media_entry",
    "fd_transfer",
}
EXPECTED_OPERATIONS = {
    "probe",
    "capabilities",
    "media_play",
    "media_transcode",
    "session_close",
}
EXPECTED_SYSCALLS = {
    "SYS_KOP_INFO": 150,
    "SYS_OPEN": 110,
    "SYS_READ": 112,
    "SYS_CLOSE": 111,
}
EXPECTED_SECURITY = {
    "system_space_only": True,
    "no_direct_drm": True,
    "no_direct_audio": True,
    "no_direct_dma": True,
    "fd_transfer_only": True,
    "dma_buf_handle_cross_process": False,
}


def fail(message: str) -> None:
    print(f"[FAIL] {message}", file=sys.stderr)
    raise SystemExit(1)


def check(condition: bool, message: str) -> None:
    if not condition:
        fail(message)
    print(f"[PASS] {message}")


def resolve_frequrnal_root(explicit: str | None, kop_root: Path) -> Path | None:
    """An explicit flag or env var wins; otherwise look beside the KOP checkout."""
    configured = explicit or os.environ.get("FREQURNAL_ROOT")
    candidates = (
        [Path(configured)] if configured
        else [parent / DEFAULT_FREQURNAL_NAME for parent in
              (kop_root.parent, kop_root.parent.parent)]
    )
    for candidate in candidates:
        if candidate.is_dir():
            return candidate.resolve()
    return None


def macro_value(header: str, name: str) -> str | None:
    match = re.search(
        rf"^#define\s+{re.escape(name)}\s+([^/\n]+)", header, re.MULTILINE
    )
    return match.group(1).strip() if match else None


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--frequrnal-root", default=None)
    parser.add_argument("--kop-root", default=None)
    args = parser.parse_args()

    kop_root = Path(args.kop_root or Path(__file__).resolve().parents[1]).resolve()
    freq_root = resolve_frequrnal_root(args.frequrnal_root, kop_root)
    if freq_root is None:
        print("[SKIP] Frequrnal checkout not found; pass --frequrnal-root or set "
              "FREQURNAL_ROOT", file=sys.stderr)
        return 2
    contract_path = freq_root / "docs" / "kop-service-contract.json"
    memory_policy_path = freq_root / "docs" / "kop-memory-policy.json"
    header_path = freq_root / "include" / "frequrnal" / "kop_service.h"
    syscall_header = freq_root / "include" / "frequrnal" / "syscall.h"
    entrypoint = freq_root / "tools" / "kop-media"
    kop_entrypoint = kop_root / "tools" / "kop-media"

    check(contract_path.is_file(), f"contract exists: {contract_path}")
    check(memory_policy_path.is_file(), f"memory policy exists: {memory_policy_path}")
    check(header_path.is_file(), f"ABI header exists: {header_path}")
    check(entrypoint.is_file(), f"stable entrypoint exists: {entrypoint}")
    check(os.access(entrypoint, os.X_OK), "stable entrypoint is executable")
    check(not kop_entrypoint.exists(), "KOP does not shadow Frequrnal's stable entrypoint")

    try:
        contract = json.loads(contract_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read contract: {exc}")

    check(contract.get("contract") == EXPECTED_CONTRACT, "contract name is stable")
    check(contract.get("magic") == EXPECTED_MAGIC, "contract magic is FRKP")
    check(contract.get("version") == EXPECTED_VERSION, "contract version is 1.0")

    abi = contract.get("abi", {})
    check(abi.get("header") == "include/frequrnal/kop_service.h", "ABI header path is declared")
    check(abi.get("struct") == "freq_kop_service_info", "ABI struct name is declared")
    check(abi.get("struct_size") == 136, "ABI struct size is 136 bytes")
    check(abi.get("endianness") == "little", "ABI endianness is little")
    check(abi.get("word_size") == 64, "ABI word size is 64-bit")

    check(set(contract.get("capabilities", [])) == EXPECTED_CAPABILITIES,
          "advertised capabilities match the stable set")
    check(set(contract.get("operations", [])) == EXPECTED_OPERATIONS,
          "advertised operations match the stable set")

    check(contract.get("required_syscalls") == EXPECTED_SYSCALLS,
          "required syscall numbers match")
    security = contract.get("security", {})
    check(security == EXPECTED_SECURITY, "security policy denies direct device and DMA access")

    future = contract.get("future", {})
    check(future.get("shared_frame_ring") is False and future.get("shared_audio_ring") is False,
          "shared rings are not advertised before RPC wiring")
    check(future.get("frame_ring_attach") is False and future.get("audio_ring_attach") is False,
          "ring attach operations remain reserved")

    try:
        memory_policy = json.loads(memory_policy_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read memory policy: {exc}")
    check(memory_policy.get("contract") == "frequrnal.kop.memory-policy",
          "memory policy contract is stable")
    check(memory_policy.get("version") == {"major": 1, "minor": 0},
          "memory policy version is 1.0")
    ownership = memory_policy.get("ownership", {})
    check("physical_frame_accounting" in ownership.get("pmm", []),
          "PMM owns physical-frame accounting")
    check("page_table_mutation" in ownership.get("vmm", []),
          "VMM owns page-table mutation")
    check("logical_page_state" in ownership.get("charm", []),
          "CHARM owns logical page-state metadata")
    check("codec_execution" in ownership.get("kop", []),
          "KOP owns codec execution")
    reserved = memory_policy.get("reserved_before_general_allocation", [])
    check({"kernel_image", "active_page_tables", "pmm_vmm_boot_metadata"}.issubset(reserved),
          "boot memory reservations are declared")
    capabilities = memory_policy.get("capabilities", {})
    check(all(capabilities.get(name) is False for name in (
        "direct_physical_frame_access", "direct_page_table_access",
        "shared_frame_ring", "shared_audio_ring", "dma_buf_handle_cross_process")),
          "KOP has no direct physical, page-table, or shared-ring capability")
    check(memory_policy.get("reclaim_enabled") is False and
          memory_policy.get("swap_enabled") is False and
          memory_policy.get("migration_enabled") is False,
          "reclaim, swap, and migration remain disabled")

    header = header_path.read_text(encoding="utf-8")
    check("FREQ_KOP_CONTRACT_NAME" in header, "header exports the contract name")
    check(macro_value(header, "FREQ_KOP_CONTRACT_MAJOR") == "UINT16_C(1)",
          "header major version is 1")
    check(macro_value(header, "FREQ_KOP_CONTRACT_MINOR") == "UINT16_C(0)",
          "header minor version is 0")
    check(macro_value(header, "FREQ_KOP_CONTRACT_MAGIC") == "UINT32_C(0x46524B50)",
          "header magic is FRKP")
    check(macro_value(header, "FREQ_KOP_INFO_STRUCT_SIZE") == "UINT32_C(136)",
          "header ABI size is 136")

    layout_source = r'''#include <stddef.h>
#include <stdint.h>
#include <frequrnal/kop_service.h>
int main(void) {
    return sizeof(struct freq_kop_service_info) == 136 &&
           offsetof(struct freq_kop_service_info, capabilities) == 16 &&
           offsetof(struct freq_kop_service_info, operations) == 24 &&
           offsetof(struct freq_kop_service_info, security_flags) == 32 &&
           offsetof(struct freq_kop_service_info, required_syscalls) == 40 &&
           offsetof(struct freq_kop_service_info, service_name) == 72 &&
           offsetof(struct freq_kop_service_info, entrypoint) == 104 ? 0 : 1;
}
'''
    with tempfile.TemporaryDirectory(prefix="frequrnal-kop-abi-") as tmp:
        tmp_path = Path(tmp)
        source_path = tmp_path / "layout.c"
        binary_path = tmp_path / "layout-check"
        source_path.write_text(layout_source, encoding="utf-8")
        compile_result = subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Werror", "-I", str(freq_root / "include"),
             str(source_path), "-o", str(binary_path)],
            capture_output=True, text=True, check=False,
        )
        check(compile_result.returncode == 0,
              "host compiler accepts the fixed-width ABI header")
        layout_result = subprocess.run([str(binary_path)], check=False)
        check(layout_result.returncode == 0,
              "compiled ABI layout matches the 136-byte contract")

    syscall_text = syscall_header.read_text(encoding="utf-8")
    check(re.search(r"^#define\s+SYS_KOP_INFO\s+150\b", syscall_text, re.MULTILINE) is not None,
          "kernel syscall header assigns SYS_KOP_INFO=150")

    entry_text = entrypoint.read_text(encoding="utf-8")
    check('KOP_ROOT="${KOP_ROOT:-' in entry_text,
          "stable entrypoint honors KOP_ROOT override")

    print("=== FREQURNAL KOP HANDOFF VALIDATION PASS ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
