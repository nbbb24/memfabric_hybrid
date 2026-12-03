#!/usr/bin/env python3
# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

import argparse
import ctypes
import json
import os
import random
from datetime import timedelta

import torch
import torch.distributed as dist
import torch_npu  # noqa: F401

from memfabric_hybrid import offload


def require_ok(result, operation):
    if result != 0:
        raise RuntimeError(f"{operation} failed: {result}")


def create_control_store(endpoint, workers, is_owner):
    host, port = endpoint.rsplit(":", 1)
    return dist.TCPStore(host, int(port), workers + 1, is_owner, timedelta(minutes=10))


def make_pool_config(rank, world, device_id, local_world, pool_bytes, alloc_bytes, store_url):
    config = offload.OffloadConfig()
    config.device_id = device_id
    config.world_size = world
    config.rank_id = rank
    config.local_world_size = local_world
    config.reserve_size = pool_bytes
    config.alloc_size = alloc_bytes
    config.store_url = store_url
    config.scene = offload.Scene.SHARED
    config.executor = offload.Executor.AICPU
    return config


def prepare_weights(pool, rank, shard_rows, entry_bytes):
    host = pool.malloc(shard_rows * entry_bytes)
    if host == 0:
        raise RuntimeError(f"rank {rank}: weight allocation failed")
    row_ids = torch.arange(shard_rows, dtype=torch.int64) + rank * shard_rows
    weights = (row_ids % 251).to(torch.uint8).view(-1, 1).repeat(1, entry_bytes)
    ctypes.memmove(host, weights.data_ptr(), weights.numel())


def verify_output(output, ids, rank, mode):
    reads = ids.numel()
    actual = output.cpu()
    active = actual[:reads]
    expected = (ids % 251).to(torch.uint8).view(-1, 1).expand_as(active)
    if not torch.equal(active, expected) or not torch.all(actual[reads:] == 255).item():
        raise RuntimeError(f"rank {rank}: AICPU {mode} gathered data mismatch, reads={reads}")


def benchmark(submit, warmup, rounds):
    for _ in range(warmup):
        submit()
    torch.npu.synchronize()
    dist.barrier()
    start = torch.npu.Event(enable_timing=True)
    end = torch.npu.Event(enable_timing=True)
    elapsed_ms = 0.0
    for _ in range(rounds):
        start.record()
        submit()
        end.record()
        end.synchronize()
        elapsed_ms += start.elapsed_time(end)
    return elapsed_ms / rounds


def main():
    parser = argparse.ArgumentParser(description="A5 Shared AICPU Engram; launch with torchrun")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--contributors", help="global ranks contributing equal weight shards, e.g. 2,3")
    source.add_argument("--owner", metavar="HOST:PORT", help="independent owner's control endpoint; single node only")
    parser.add_argument("--entry-bytes", type=int, default=256, help="bytes per Engram weight row (default: 256)")
    parser.add_argument(
        "--reads",
        type=int,
        nargs="+",
        default=[32],
        help="unique weight lookups per rank and per gather, e.g. 32 1024 8192 131072",
    )
    parser.add_argument("--warmup", type=int, default=5)
    parser.add_argument("--rounds", type=int, default=20)
    args = parser.parse_args()
    rank = int(os.environ["RANK"])
    world = int(os.environ["WORLD_SIZE"])
    local_world = int(os.environ["LOCAL_WORLD_SIZE"])
    device_id = int(os.environ["LOCAL_RANK"])
    worker_rank = rank
    workers = world
    if args.owner is not None:
        if local_world != world:
            parser.error("independent owner mode requires all workers on one node")
        rank += 1
        world += 1
        local_world = world
    contributors = [0] if args.owner is not None else sorted({int(item) for item in args.contributors.split(",")})
    if not contributors or contributors[0] < 0 or contributors[-1] >= world:
        parser.error("contributors must be valid global ranks")
    if not 0 < args.entry_bytes <= 65536:
        parser.error("entry-bytes must be in [1, 65536]")
    if any(not 0 < reads <= (1 << 31) - 1 for reads in args.reads):
        parser.error("reads must fit a positive int32 count")
    if args.warmup < 0 or args.rounds <= 0:
        parser.error("warmup must be nonnegative and rounds must be positive")
    max_reads = max(args.reads)
    shard_rows = (max_reads + len(contributors) - 1) // len(contributors)
    if shard_rows > (1 << 32) // world:
        parser.error("weight shards exceed the 32-bit global ID space; reduce reads or add contributors")
    total_rows = shard_rows * len(contributors)
    shard_bytes = shard_rows * args.entry_bytes
    gib = 1 << 30
    pool_bytes = ((shard_bytes + gib - 1) // gib) * gib
    query_rng = random.Random(rank)

    torch.npu.set_device(device_id)
    device = torch.device("npu", device_id)
    print(
        f"role=worker pid={os.getpid()} worker_rank={worker_rank} offload_rank={rank} "
        f"world_size={world} device={device_id} contributor={rank in contributors}",
        flush=True,
    )
    owner_store = None
    if args.owner is not None:
        owner_store = create_control_store(args.owner, workers, False)
        layout = {
            "workers": workers,
            "rows": shard_rows,
            "entry_bytes": args.entry_bytes,
            "pool_bytes": pool_bytes,
            "store_url": os.environ["ASCEND_MF_STORE_URL"],
        }
        if worker_rank == 0:
            owner_store.set("layout", json.dumps(layout))
        if json.loads(owner_store.get("layout")) != layout:
            raise RuntimeError("all workers must use the same Engram layout and offload Store")
    dist.init_process_group("gloo")
    config = make_pool_config(
        rank,
        world,
        device_id,
        local_world,
        pool_bytes,
        pool_bytes if rank in contributors else 0,
        os.environ["ASCEND_MF_STORE_URL"],
    )
    pool = offload.Offload()
    graph = None
    completed = False
    try:
        require_ok(pool.initialize(config), "initialize")

        if rank in contributors:
            prepare_weights(pool, rank, shard_rows, args.entry_bytes)
        if owner_store is not None:
            owner_store.wait(["weights_ready"])

        output = torch.empty((max_reads, args.entry_bytes), dtype=torch.uint8, device=device)
        ids = torch.zeros(max_reads, dtype=torch.int64, device=device)
        count = torch.zeros(1, dtype=torch.int32, device=device)
        require_ok(
            pool.register_memory(output.data_ptr(), output.numel() * output.element_size()),
            "register_memory",
        )
        require_ok(pool.register_entry_table(args.entry_bytes, shard_rows), "register_entry_table")
        torch.npu.synchronize()
        dist.barrier()

        def gather():
            require_ok(pool.entry_gather(output, ids, count, device), "entry_gather")

        stream = torch.npu.Stream(device=device)
        with torch.npu.stream(stream):
            for reads in args.reads:
                selected = query_rng.sample(range(total_rows), reads)
                ids_cpu = torch.tensor(
                    [contributors[index // shard_rows] * shard_rows + index % shard_rows for index in selected],
                    dtype=torch.int64,
                )
                ids[:reads].copy_(ids_cpu)
                count.fill_(reads)
                output.fill_(255)

                gather()
                stream.synchronize()
                verify_output(output, ids_cpu, rank, "eager")
                eager_ms = benchmark(gather, args.warmup, args.rounds)

                if graph is None:
                    graph = torch.npu.NPUGraph()
                    with torch.npu.graph(graph, stream=stream, capture_error_mode="global"):
                        gather()
                ids_cpu = ids_cpu.flip(0)
                ids[:reads].copy_(ids_cpu)
                output.fill_(255)
                graph.replay()
                stream.synchronize()
                verify_output(output, ids_cpu, rank, "graph")
                graph_ms = benchmark(graph.replay, args.warmup, args.rounds)
                for mode, elapsed_ms in (("eager", eager_ms), ("graph", graph_ms)):
                    bandwidth = reads * args.entry_bytes / (elapsed_ms * 1e6) if elapsed_ms > 0 else 0.0
                    print(
                        f"rank={rank} device={device_id} executor=aicpu mode={mode} reads={reads} "
                        f"entry_bytes={args.entry_bytes} avg_us={elapsed_ms * 1000:.3f} GB/s={bandwidth:.3f} "
                        f"rounds={args.rounds} verified",
                        flush=True,
                    )

        dist.barrier()
        completed = True
    finally:
        try:
            torch.npu.synchronize()
        finally:
            if graph is not None:
                graph.reset()
            pool.uninitialize()
            dist.destroy_process_group()
            if owner_store is not None:
                owner_store.set(f"worker_done/{rank}", "ok" if completed else "error")


if __name__ == "__main__":
    main()
