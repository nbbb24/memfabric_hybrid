# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

"""Pairwise phases: initiator ranks copy to the matching rank of the other group, targets only serve slots."""

import json
import logging
import os
import sys
import time

import torch

from memfabric_hybrid import bm

from ..common.data import generate_data, wrong_bytes
from ..common.native import configure_worker_logging, require_ok
from ..common.pairwise import PairwiseBenchmark, rows_to_report
from ..common.sync import BenchmarkSync, PeerFailedError
from .rank import BmRank

LOGGER = logging.getLogger(__name__)
_POISON = 0xA5
_COPY_TYPE = {
    ("write", "device"): bm.BmCopyType.L2G,
    ("write", "host"): bm.BmCopyType.H2G,
    ("read", "device"): bm.BmCopyType.G2L,
    ("read", "host"): bm.BmCopyType.G2H,
}


class _Case:
    """Addresses and data of one (direction, block size) on one rank; holds no native resource."""

    def __init__(self, phase, size, batch, rank, peer):
        self.phase, self.size, self.batch, self.rank, self.peer = phase, size, batch, rank, peer
        self.length = size * batch
        self.remote = None
        self.copy_args = None
        self._expected = None

    @property
    def expected(self):
        """Standalone slices use their Proxy's pattern; default pairs use the group 0 rank's pattern."""
        if self._expected is None:
            rank_id = self.rank.rank_id
            params = self.rank.params
            source_rank = rank_id if params.is_standalone or params.group_of(rank_id) == 0 else self.peer
            self._expected = torch.zeros(self.length, dtype=torch.uint8)
            generate_data(self._expected, source_rank)
        return self._expected

    @property
    def local(self):
        return self.rank.buffer(self.phase.local_mem)[: self.length]

    def prepare_initiator(self):
        self.remote = self.rank.slot(self.peer, self.phase.peer_mem, self.rank.params.slot_offset(self.rank.rank_id))
        writer = self.phase.op == "write"
        local_ptr = self.local.data_ptr()
        source, destination = (local_ptr, self.remote) if writer else (self.remote, local_ptr)
        offsets = [index * self.size for index in range(self.batch)]
        self.copy_args = {
            "src_addrs": [source + offset for offset in offsets],
            "dst_addrs": [destination + offset for offset in offsets],
            "sizes": [self.size] * self.batch,
            "count": self.batch,
            "type": _COPY_TYPE[(self.phase.op, self.phase.local_mem)],
        }
        if writer or self.rank.params.is_standalone:
            self._fill_local(self.expected)
        if not writer:
            if self.rank.params.is_standalone:
                ret = self.rank.handle.copy_data(local_ptr, self.remote, self.length, bm.BmCopyType.L2G)
                require_ok(ret, f"seed Provider slice peer={self.peer} length={self.length}")
            self._fill_local(_POISON)

    def seed_own_slot(self):
        """Read-phase target: place the known pattern in its own slot with an untimed local copy."""
        staging = self.rank.buffer("device")[: self.length]
        staging.copy_(self.expected)
        torch.npu.synchronize()
        own = self.rank.slot(self.rank.rank_id, self.phase.peer_mem)
        ret = self.rank.handle.copy_data(staging.data_ptr(), own, self.length, bm.BmCopyType.L2G)
        require_ok(ret, f"seed own slot rank={self.rank.rank_id} length={self.length}")

    def copy_batches(self, count):
        copy = self.rank.handle.copy_data_batch
        for _ in range(count):
            ret = copy(**self.copy_args)
            if ret != 0:
                require_ok(ret, "copy_data_batch")

    def connect(self):
        """BM has joined its pool before the case starts."""

    def warmup(self, count):
        for _ in range(count):
            require_ok(self.rank.handle.copy_data_batch(**self.copy_args), "warmup copy_data_batch")
        # A measured no-op copy must not pass verification with warmup data.
        if self.phase.op == "write":
            self._fill_local(_POISON)
            copy_type = _COPY_TYPE[("write", self.phase.local_mem)]
            ret = self.rank.handle.copy_data(self.local.data_ptr(), self.remote, self.length, copy_type)
            require_ok(ret, "poison target slot")
            self._fill_local(self.expected)
        else:
            self._fill_local(_POISON)

    def verify(self):
        if self.phase.op == "write":
            self._fill_local(_POISON)
            read_back = _COPY_TYPE[("read", self.phase.local_mem)]
            ret = self.rank.handle.copy_data(self.remote, self.local.data_ptr(), self.length, read_back)
            require_ok(ret, "verify read back")
        wrong = wrong_bytes(self.expected, self.local.cpu())
        if wrong:
            raise RuntimeError(f"data verification failed: rank={self.rank.rank_id} wrong_bytes={wrong}")

    def _fill_local(self, value):
        local = self.local
        if isinstance(value, torch.Tensor):
            local.copy_(value)
        else:
            local.fill_(value)
        torch.npu.synchronize()


def _teardown_provider(rank, sync, params, proxies_exited):
    deadline = time.monotonic() + params.sync_timeout
    providers = params.provider_ranks
    rank_id = rank.rank_id
    sync.wait_event(proxies_exited, "local Proxy exit", deadline)
    sync.set(f"local_proxies_exited/{rank_id}", "ready")
    sync.wait_keys([f"local_proxies_exited/{peer}" for peer in providers], "local_proxies_exited", deadline)
    cleanup_key = f"provider cleanup/{rank_id}"
    try:
        rank.cleanup_provider()
    except Exception as error:
        sync.set(cleanup_key, json.dumps([False, str(error)]))
        raise
    sync.set(cleanup_key, json.dumps([True, ""]))
    sync.wait_keys([f"provider cleanup/{peer}" for peer in providers], "provider cleanup", deadline)
    for peer in providers:
        ok, msg = json.loads(sync.get(f"provider cleanup/{peer}"))
        if not ok:
            raise PeerFailedError(f"Provider cleanup failed: rank={peer}: {msg}")
    sync.set(f"provider cleanup ack/{rank_id}", "done")
    if rank_id == 0:
        sync.wait_keys([f"provider cleanup ack/{peer}" for peer in providers], "provider cleanup ack", deadline)


def run_rank(params, rank_id, local_index, queue, proxies_exited=None):
    """Own native resources until the child exits, after flushing its report to the parent."""
    configure_worker_logging(params.log)
    sync = None
    exit_code = 1
    try:
        sync = BenchmarkSync(params, rank_id)
        sync.agree(params.signature())
        rank = BmRank(params, rank_id, local_index)
        rank.initialize()
        bench = PairwiseBenchmark(rank, sync, params, _Case)
        results = bench.run()
        sync.publish(results)
        sync.barrier("results published")
        rows = rows_to_report(params, rank_id, sync, results)
        rank.unregister_buffers()
        sync.barrier("finished")
        if rank.is_provider:
            _teardown_provider(rank, sync, params, proxies_exited)
        queue.put({"rank_id": rank_id, "results": rows})
        exit_code = 0
    except Exception as error:  # noqa: BLE001 - report every worker failure to the parent
        LOGGER.error(
            "benchmark rank failed: rank=%s device=%s error=%s",
            rank_id,
            "Provider" if params.is_provider(rank_id) else params.local_device_id(rank_id),
            error,
        )
        queue.put({"rank_id": rank_id, "error": str(error)})
        if sync is not None:
            if not isinstance(error, PeerFailedError):
                sync.fail(str(error))
            sync.finish_failure()
    finally:
        # Leave ACKs and Python barriers cannot drain native REMOVE callbacks.
        # Returning would destroy pybind handles while those callbacks still use
        # them. Flush IPC first, then let process exit reclaim native resources
        # without running handle/interpreter destructors, including on failure.
        try:
            queue.close()
            queue.join_thread()
            sys.stdout.flush()
            sys.stderr.flush()
        except BaseException as error:  # noqa: BLE001 - the worker must exit even if flushing fails
            exit_code = 1
            LOGGER.error("failed to flush rank report: rank=%s error=%s", rank_id, error)
        finally:
            os._exit(exit_code)
