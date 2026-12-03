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
import json
import os

import torch
import torch_npu  # noqa: F401

from memfabric_hybrid import offload
from shared_engram_aicpu import create_control_store, make_pool_config, prepare_weights, require_ok


def main():
    parser = argparse.ArgumentParser(description="Independent A5 Engram DRAM owner on device 0")
    parser.add_argument("--workers", type=int, required=True, help="number of worker processes in the other terminal")
    parser.add_argument("--listen", default="127.0.0.1:18501", metavar="HOST:PORT", help="owner control endpoint")
    args = parser.parse_args()
    if args.workers <= 0:
        parser.error("workers must be positive")

    torch.npu.set_device(0)
    world = args.workers + 1
    print(
        f"role=owner pid={os.getpid()} offload_rank=0 world_size={world} device=0 "
        f"control={args.listen} waiting for {args.workers} workers",
        flush=True,
    )
    store = create_control_store(args.listen, args.workers, True)
    layout = json.loads(store.get("layout"))
    if layout["workers"] != args.workers:
        raise RuntimeError("owner --workers must match torchrun --nproc-per-node")
    config = make_pool_config(0, world, 0, world, layout["pool_bytes"], layout["pool_bytes"], layout["store_url"])
    pool = offload.Offload()
    try:
        require_ok(pool.initialize(config), "owner initialize")
        prepare_weights(pool, 0, layout["rows"], layout["entry_bytes"])
        store.set("weights_ready", "1")
        print(
            f"owner ready: device=0 rows={layout['rows']} entry_bytes={layout['entry_bytes']} "
            f"dram_bytes={layout['pool_bytes']}; retaining DRAM until all workers finish",
            flush=True,
        )
        done_keys = [f"worker_done/{rank}" for rank in range(1, world)]
        store.wait(done_keys)
        failed = [rank for rank in range(1, world) if store.get(f"worker_done/{rank}") != b"ok"]
        if failed:
            raise RuntimeError(f"workers failed: {failed}")
        print("owner: all workers verified and released their offload instances; releasing DRAM", flush=True)
    finally:
        torch.npu.synchronize()
        pool.uninitialize()


if __name__ == "__main__":
    main()
