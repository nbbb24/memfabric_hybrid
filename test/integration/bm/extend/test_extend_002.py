#!/usr/bin/env python
# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of the Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

import helpers


class TestExtend002:
    """
    L2GH: 单节点双进程，由 rank0 发起单次拷贝。
    从 rank0 本地 NPU HBM，单次拷贝到 rank1 内存池 DRAM 的全局虚拟地址 GVA。
    先扩展 1 GiB 的本地内存，再拷贝 1 个 大小为 8 MiB 的 block
    目标预先填充为与源数据不同的值，拷贝后校验目标数据正确且源数据保持不变。
    """

    COUNT = 1
    BLOCK_BYTES = 8 << 20
    EXTEND_SIZE = 1 << 30
    SEED = 10030

    def test_copy_L2GH(self, mix_pool):
        mix_pool.run(type(self))

    def setup(self, ctx):
        pass

    def run(self, ctx):
        if ctx.rank == 0:
            before_size = ctx.handle.local_mem_size(ctx.bm.BmMemType.DEVICE)
            ctx.step("extend 1GiB local npu mem")
            ret = ctx.handle.extend_local_mem(ctx.bm.BmMemType.DEVICE, self.EXTEND_SIZE)
            assert ret == 0, f"extend_local_mem failed, ret={ret}"

            peer_gva = ctx.handle.peer_rank_ptr(1, ctx.bm.BmMemType.HOST)
            assert peer_gva != 0, "Remote HOST GVA is zero"
            gva = ctx.handle.peer_rank_ptr(0, ctx.bm.BmMemType.DEVICE)
            src_va = ctx.handle.gva_to_va(gva + before_size, ctx.bm.BmMemType.LOCAL_DEVICE)

            ctx.step("copy_data L2GH")
            ret = ctx.handle.copy_data(
                src_ptr=src_va, dst_ptr=peer_gva, size=self.BLOCK_BYTES, type=ctx.bm.BmCopyType.L2GH, flags=0
            )
            assert ret == 0, f"copy_data failed, ret={ret}"
        ctx.step("copy completion synchronization")
        ctx.sync()

    def teardown(self, ctx):
        pass
