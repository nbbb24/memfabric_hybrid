# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

"""Render the benchmark configuration and the per-direction bandwidth matrix."""

import sys


def format_size(size):
    for suffix, unit in (("G", 1024**3), ("M", 1024**2), ("K", 1024)):
        if size >= unit and size % unit == 0:
            return f"{size // unit}{suffix}"
    return f"{size}B"


def print_table(headers, rows):
    rows = [tuple(str(value) for value in row) for row in (headers, *rows)]
    widths = [max(len(value) for value in column) for column in zip(*rows)]
    border = "+" + "+".join("-" * (width + 2) for width in widths) + "+"
    print(border)
    for index, row in enumerate(rows):
        print("| " + " | ".join(f"{value:<{width}}" for value, width in zip(row, widths)) + " |")
        if index == 0:
            print(border)
    print(border)


def print_peer_hint(host):
    print(
        f"[benchmark] Waiting for {host}. If you have not started it yet, run the same command on {host}.", flush=True
    )


def _direction_field(params):
    if params.group < 0:
        return ("Directions", ", ".join(phase.name for phase in params.phases))
    ranks = range(params.rank_start, params.rank_start + params.local_rank_size)
    local = [phase.name for phase in params.phases if any(params.is_initiator(rank, phase) for rank in ranks)]
    return ("Directions (initiated here)", ", ".join(local) or "none")


def _standalone_fields(params):
    if not params.is_standalone:
        return []
    return [
        ("Local Providers", 1),
        ("Local Proxies", params.proxy_count),
        ("DRAM per Provider", format_size(params.dram_size)),
    ]


def _start_fields(params):
    block = ", ".join(format_size(size) for size in params.block_sizes)
    if params.batch_size is None:
        batch = f"auto ({format_size(params.transfer_size)} target per copy, at least 1 block)"
    else:
        batch = params.batch_size
    fields = [
        ("Protocol", params.protocol),
        _direction_field(params),
        ("NPU cards (physical)", ", ".join(str(device) for device in params.devices)),
    ]
    fields.extend(_standalone_fields(params))
    if params.idle_devices:
        idle = ", ".join(str(device) for device in params.idle_devices)
        fields.append(("Unused NPU cards", f"{idle} (pairs need an even card count on one machine)"))
    fields += [
        ("Config store", params.store_url),
        ("Local NIC", params.nic),
        ("Block size", block),
        ("Batch size", batch),
        ("Copy count", params.copy_count),
        ("Warmup count", params.warmup_count),
    ]
    if params.local_hbm_size:
        fields.append(("HBM per rank", format_size(params.local_hbm_size)))
    if params.backend == "trans":
        fields = [(label, value) for label, value in fields if label != "Config store"]
        fields.extend(
            [
                ("Sync store", f"tcp://{params.sync_host}:{params.sync_port}"),
                ("Local control IP", params.local_ip),
            ]
        )
    return fields


def print_start(params):
    fields = _start_fields(params)
    print("\n" + "=" * 88, flush=True)
    print(f"[benchmark] Starting {params.backend.upper()} benchmark", flush=True)
    for label, value in fields:
        print(f"  {label}: {value}", flush=True)
    resource = "memory pools" if params.backend == "bm" else "registered buffers"
    print(f"[benchmark] Initializing workers, {resource} and connections...", flush=True)
    print("=" * 88, flush=True)


def build_matrix(results, params):
    groups = {}
    for row in sorted(results, key=lambda row: row["rank_id"]):
        key = row["copy_size"], row["direction"]
        groups.setdefault(key, []).append(row["bandwidth_gbps"])

    matrix = []
    for size in params.block_sizes:
        for phase in params.phases:
            values = groups.get((size, phase.name))
            if values:
                matrix.append(
                    {
                        "block_size_bytes": size,
                        "direction": phase.name,
                        "bandwidth_gbps": sum(values) / len(values),
                    }
                )
    return matrix


def print_matrix(params, matrix):
    """One column per direction in plan order and one row per block size."""
    if not matrix:
        print("[benchmark] PASS: this command initiated no copies; the machine that owns --ip prints the results.")
        sys.stdout.flush()
        return
    names = list(dict.fromkeys(cell["direction"] for cell in matrix))
    formatted = {(cell["block_size_bytes"], cell["direction"]): f"{cell['bandwidth_gbps']:.3f}" for cell in matrix}
    rows = [(format_size(size), *(formatted.get((size, name), "-") for name in names)) for size in params.block_sizes]
    print()
    print_table(("Block", *(f"{name}(GB/s)" for name in names)), rows)
    sys.stdout.flush()


def _print_details(results, names):
    order = {name: index for index, name in enumerate(names)}
    rows = sorted(results, key=lambda row: (order[row["direction"]], row["copy_size"], row["rank_id"]))
    print("\nPer-rank details")
    print_table(
        ("Direction", "NPU", "Rank", "Peer", "Block", "CopyCount", "Time(us)", "BW(GB/s)"),
        [
            (
                row["direction"],
                row["device_id"],
                row["rank_id"],
                row["peer_rank_id"],
                format_size(row["copy_size"]),
                row["copy_count"],
                f"{row['total_time_us']:.1f}",
                f"{row['bandwidth_gbps']:.3f}",
            )
            for row in rows
        ],
    )
