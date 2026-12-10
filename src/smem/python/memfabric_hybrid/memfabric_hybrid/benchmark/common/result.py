# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

"""Versioned bandwidth report shared by BM and Trans."""

import dataclasses
import json
import os
import platform
import re
import tempfile
from datetime import datetime, timezone
from decimal import Decimal
from pathlib import Path
from urllib.parse import urlsplit

from memfabric_hybrid.env_utils import get_ascend_home, get_benchmark_soc

from .output import format_size, print_table

SCHEMA_VERSION = 5
_REGRESSION_DIRECTIONS = {"D2rD", "rD2D", "D2rH", "rH2D"}


def _positive_int(value):
    return isinstance(value, int) and not isinstance(value, bool) and value > 0


@dataclasses.dataclass(frozen=True)
class BenchmarkResult:
    path: Path
    environment: dict
    requested: dict
    parameters: dict
    matrix: dict[tuple[int, str], Decimal]
    batches: dict[int, int]

    @classmethod
    def load(cls, path):
        path = Path(path)
        with path.open(encoding="utf-8-sig") as stream:
            report = json.load(stream, parse_float=Decimal)
        version = report.get("schema_version") if isinstance(report, dict) else None
        if not _positive_int(version) or version != SCHEMA_VERSION:
            raise ValueError(f"{path}: expected benchmark schema version 5")
        if not isinstance(report.get("matrix"), list):
            raise TypeError(f"{path}: expected matrix list")
        matrix = {}
        for row in report["matrix"]:
            size, direction = row["block_size_bytes"], row["direction"]
            if not _positive_int(size) or not isinstance(direction, str) or not direction:
                raise ValueError(f"{path}: invalid matrix coordinates")
            key = size, direction
            if key in matrix:
                raise ValueError(f"{path}: duplicate matrix cell {key}")
            value = row["bandwidth_gbps"]
            if type(value) not in (int, Decimal) or not Decimal(value).is_finite() or value < 0:
                raise ValueError(f"{path}: invalid bandwidth at {key}")
            matrix[key] = Decimal(value)
        if not matrix:
            raise ValueError(f"{path}: empty matrix")
        sections = {}
        for key in ("parameters", "environment", "requested"):
            value = report.get(key)
            if value is not None and not isinstance(value, dict):
                raise ValueError(f"{path}: invalid {key} section")
            sections[key] = {} if value is None else value
        batches = {}
        batches_raw = sections["parameters"].get("batches", [])
        if not isinstance(batches_raw, list):
            raise TypeError(f"{path}: expected batches list")
        for row in batches_raw:
            size, count = row["block_size_bytes"], row["batch_size"]
            if not _positive_int(size) or size in batches or not _positive_int(count):
                raise ValueError("invalid effective batch configuration")
            batches[size] = count
        return cls(path=path, matrix=matrix, batches=batches, **sections)

    def replay_options(self, *, device=None, nic=None, local_ip=None) -> list[str]:
        params = self.parameters
        requested = self.requested
        if not params or not requested:
            raise ValueError("base lacks replay parameters; use --current for offline comparison")
        for key in ("world_size", "local_rank_size"):
            if not _positive_int(params.get(key)):
                raise ValueError(f"baseline {key} must be a positive integer, got {params.get(key)!r}")
        if params["world_size"] != params["local_rank_size"]:
            raise ValueError("cross-host replay requires explicit peer setup; use --current")
        if requested["local_ip"] == "configured" and not local_ip:
            raise ValueError("supply --local-ip to replace the redacted Trans address")
        phases, sizes = params["phases"], params["block_sizes"]
        if not isinstance(phases, list) or not phases or not all(isinstance(name, str) and name for name in phases):
            raise ValueError("invalid baseline phases")
        if not isinstance(sizes, list) or not sizes or not all(_positive_int(size) for size in sizes):
            raise ValueError("invalid baseline block sizes")
        options = [
            "benchmark",
            f"--backend={params['backend']}",
            "--protocol",
            params["protocol"],
            "--direction",
            ",".join(phases),
            "--block-size",
            ",".join(map(str, sizes)),
            "--copy-count",
            str(params["copy_count"]),
            "--warmup-count",
            str(params["warmup_count"]),
        ]
        if params["batch_size"] is None:
            options.extend(["--transfer-size", str(params["transfer_size"])])
        else:
            options.extend(["--batch-size", str(params["batch_size"])])
        sdma_aicpu = params.get("sdma_aicpu", False)
        if not isinstance(sdma_aicpu, bool):
            raise TypeError("expected a boolean sdma_aicpu in base parameters")
        if sdma_aicpu:
            options.append("--sdma-aicpu")
        device = device if device is not None else requested.get("device")
        if device is not None:
            options.extend(["--device", str(device)])
        if local_ip:
            options.extend(["--local-ip", local_ip])
        # Single-host reports redact addresses. Use the standard local endpoints
        # and preserve their recorded ports; allow an explicit NIC on this host.
        for name, template, max_port in (
            ("ip", "tcp://127.0.0.1:{port}", 65534),
            ("nic", "tcp://0.0.0.0:{port}", 65535),
        ):
            if name == "nic" and nic is not None:
                override = urlsplit(nic)
                if override.scheme != "tcp" or not override.hostname or not override.port:
                    raise ValueError("--nic must be tcp://<host>:<port> with a positive port")
                options.extend(["--nic", nic])
                continue
            endpoint = requested[name]
            port = endpoint["port"]
            if endpoint["scheme"] != "tcp" or not _positive_int(port) or port > max_port:
                raise ValueError(f"invalid {name} endpoint in base")
            options.extend(["--" + name, template.format(port=port)])
        return options

    def validate_replay(self, params):
        _, generation = get_benchmark_soc()
        effective = dict(vars(params), pair_count=params.pair_count)
        errors = self._configuration_errors(effective, {"generation": generation})
        if params.local_rank_size != self.parameters["local_rank_size"]:
            errors.append("use --device to select the matching devices")
        if [phase.name for phase in params.phases] != self.parameters["phases"]:
            errors.append("resolved directions differ from baseline phases")
        if {size: params.batch_for(size) for size in params.block_sizes} != self.batches:
            errors.append("resolved block sizes or effective batches differ from baseline")
        if errors:
            raise ValueError("replay configuration mismatch: " + "; ".join(errors))

    def _configuration_errors(self, parameters, environment) -> list[str]:
        errors = []
        fields = ["backend", "protocol", "world_size", "local_rank_size", "pair_count", "copy_count", "warmup_count"]
        if self.parameters.get("protocol") == "sdma" and (
            "sdma_aicpu" in self.parameters or "sdma_aicpu" in parameters
        ):
            fields.append("sdma_aicpu")
        for lhs, rhs, keys in (
            (self.parameters, parameters, fields),
            (self.environment, environment, ("generation",)),
        ):
            for key in keys:
                left = lhs.get(key)
                right = rhs.get(key)
                if left is None or type(left) is not type(right) or left != right:
                    errors.append(f"{key}: {left} -> {right}")
        return errors

    def _print_notices(self, current: "BenchmarkResult", errors: list[str]) -> None:
        for field in ("cann_version", "hdk_version", "mf_version", "source_sha"):
            old = self.environment.get(field)
            new = current.environment.get(field)
            if old != new:
                print(f"[compare] {field}: {old} -> {new}")
        if self.environment.get("generation") == "A5":
            print(
                "[compare] Scope: reported generation and workload. A5 platform subtype and network subprotocol "
                "are not verified by standard v5 reports."
            )
        if self.parameters.get("protocol") == "sdma" and all(
            "sdma_aicpu" not in report.parameters for report in (self, current)
        ):
            print("[compare] SDMA kernel variant was not recorded in either report.")
        for message in errors:
            print(f"[compare] {message}")

    def compare(self, current: "BenchmarkResult", display: str, threshold: Decimal) -> int:
        units = {"percent": "%", "delta": "GB/s", "both": "% (GB/s)"}
        left, right = self.matrix, current.matrix
        errors = self._configuration_errors(current.parameters, current.environment)
        self._print_notices(current, errors)
        left_batches, right_batches = self.batches, current.batches
        keys = list(dict.fromkeys((*left, *right)))
        directions = list(dict.fromkeys(direction for _, direction in keys))
        rows = []
        compared = 0
        drops = []
        regressions = 0
        for size in sorted({size for size, _ in keys}):
            row = [format_size(size)]
            batch_matches = size in left_batches and left_batches[size] == right_batches.get(size)
            if not batch_matches and any(
                (size, direction) in left and (size, direction) in right for direction in directions
            ):
                print(f"[compare] {format_size(size)}: effective batch differs or is unavailable")
            for direction in directions:
                key = size, direction
                if errors or not batch_matches or key not in left or key not in right:
                    row.append("/")
                    continue
                if left[key] == 0:
                    print(f"[compare] {row[0]} {direction}: zero baseline bandwidth")
                    row.append("/")
                    continue
                difference = right[key] - left[key]
                percent = difference * 100 / left[key]
                compared += 1
                # Fuse the threshold product and addition so exact boundary values are not rounded twice.
                if left[key].fma(threshold, difference * 100) <= 0:
                    if direction in _REGRESSION_DIRECTIONS:
                        regressions += 1
                    drops.append(
                        (
                            row[0],
                            direction,
                            left_batches[size],
                            f"{left[key]:.3f}",
                            f"{right[key]:.3f}",
                            f"{percent:+.2f}%",
                        )
                    )
                if display == "percent":
                    row.append(f"{percent:+.2f}%")
                elif display == "delta":
                    row.append(f"{difference:+.3f}")
                else:
                    row.append(f"{percent:+.2f}% ({difference:+.3f})")
            rows.append(row)
        unit = units[display]
        print(f"[compare] {current.path.name} vs {self.path.name} | change in {unit}")
        print_table(("Block", *directions), rows)
        if drops:
            print(f"[compare] Bandwidth drops of at least {threshold}%")
            print_table(("Block", "Direction", "Batch", "Base (GB/s)", "Current (GB/s)", "Change"), drops)
        missing = len(left.keys() - right.keys())
        added = len(right.keys() - left.keys())
        incomplete = len(left) != compared
        if incomplete:
            status, code = "INCOMPARABLE", 2
        elif regressions:
            status, code = "REGRESSION", 1
        else:
            status, code = "PASS", 0
        print(
            f"[compare] {status} | compared={compared}/{len(left)} missing={missing} added={added} "
            f"regressions={regressions} drops={len(drops)} threshold={threshold}%"
        )
        return code


def requested_options(args):
    requested = {
        key: getattr(args, key)
        for key in (
            "backend",
            "device",
            "direction",
            "protocol",
            "block_size",
            "batch_size",
            "transfer_size",
            "copy_count",
            "warmup_count",
            "log",
        )
    }
    for key in ("ip", "nic"):
        endpoint = urlsplit(getattr(args, key))
        requested[key] = {"scheme": endpoint.scheme, "port": endpoint.port}
    requested["local_ip"] = "configured" if args.local_ip else "auto"
    return requested


def _fields(path):
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return {}
    fields = {}
    for line in lines:
        match = re.fullmatch(r"\s*([^:=]+?)\s*[:=]\s*(.+?)\s*", line)
        if match:
            fields[match[1].lower()] = match[2]
    return fields


def collect_environment():
    soc, generation = get_benchmark_soc()
    driver = _fields(Path("/usr/local/Ascend/driver/version.info"))
    cann_root = Path(get_ascend_home())
    cann_version = None
    for filename in (
        f"{platform.machine()}-linux/ascend_toolkit_install.info",
        "ascend_toolkit_install.info",
        "version.cfg",
        "version.info",
    ):
        cann_version = _fields(cann_root / filename).get("version")
        if cann_version:
            break
    mf = _fields(Path(__file__).resolve().parents[2] / "VERSION")
    commit = mf.get("git", "")
    return {
        "soc": soc,
        "generation": generation,
        "hdk_version": driver.get("package_version") or driver.get("version"),
        "cann_version": cann_version,
        "mf_version": mf.get("mf version"),
        "source_sha": commit if re.fullmatch(r"[0-9a-fA-F]{40}", commit) else None,
    }


def write_result(path, params, requested, matrix):
    path = Path(path)
    parameters = dataclasses.asdict(params)
    for field in ("store_url", "nic", "sync_host", "local_ip", "rank_start", "group", "device_indices", "devices"):
        del parameters[field]
    parameters["pair_count"] = params.pair_count
    parameters["phases"] = [phase.name for phase in params.phases]
    parameters["batches"] = [
        {"block_size_bytes": size, "batch_size": params.batch_for(size)} for size in params.block_sizes
    ]

    report = {
        "schema_version": SCHEMA_VERSION,
        "created_at": datetime.now(timezone.utc).isoformat(),
        "environment": collect_environment(),
        "requested": requested,
        "parameters": parameters,
        "matrix": matrix,
    }
    with tempfile.TemporaryDirectory(dir=path.parent) as directory:
        temporary = Path(directory) / "report.json"
        with temporary.open("w", encoding="utf-8") as stream:
            json.dump(report, stream, indent=2, allow_nan=False)
            stream.write("\n")
        os.replace(temporary, path)
