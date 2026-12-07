# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

import helpers


class TestCopyDataBatch010:
    COUNT = 4
    BLOCK_BYTES = 8 << 20
    SEED = 5110

    def test_batch_copy_d2gd(self, hbm_pool):
        hbm_pool.run(type(self))

    def setup(self, ctx):
        self.expected = []
        self.buffers = []
        self.owned_npu = []
        self.registered = []
        self.expected = [helpers.expected(ctx, self.SEED, block, self.BLOCK_BYTES) for block in range(self.COUNT)]
        if ctx.rank == 0:
            for block, values in enumerate(self.expected):
                raw, view = helpers.make_npu_buffer(ctx, block, self.BLOCK_BYTES)
                self.owned_npu.append((raw, view))
                ctx.step(f"handle.register NPU block={block}")
                ret = ctx.handle.register(view.data_ptr(), self.BLOCK_BYTES)
                assert ret == 0, f"register failed, block={block}, ret={ret}"
                self.registered.append((raw, view))
                self.buffers.append(view)
                helpers.fill(view, values, poison=False)
        else:
            device = ctx.bm.BmMemType.DEVICE
            assert ctx.handle.local_mem_size(device) >= self.COUNT * self.BLOCK_BYTES, "Owner HBM pool is too small"
            self.owner_gva = ctx.handle.peer_rank_ptr(1, device)
            assert self.owner_gva != 0, "Owner DEVICE GVA is zero"
            for block, values in enumerate(self.expected):
                ctx.step(f"poison owner HBM block={block}")
                poison = values.bitwise_not()
                ret = ctx.handle.copy_data(
                    src_ptr=poison.data_ptr(),
                    dst_ptr=self.owner_gva + block * self.BLOCK_BYTES,
                    size=self.BLOCK_BYTES,
                    type=ctx.bm.BmCopyType.H2G,
                    flags=0,
                )
                assert ret == 0, f"owner HBM initialization failed, block={block}, ret={ret}"
        ctx.npu.synchronize()
        ctx.step("seed synchronization")
        ctx.sync()

    def run(self, ctx):
        if ctx.rank == 0:
            peer_gva = ctx.handle.peer_rank_ptr(1, ctx.bm.BmMemType.DEVICE)
            assert peer_gva != 0, "Remote DEVICE GVA is zero"
            ctx.step("copy_data_batch L2G to peer HBM")
            ret = ctx.handle.copy_data_batch(
                src_addrs=[buffer.data_ptr() for buffer in self.buffers],
                dst_addrs=[peer_gva + block * self.BLOCK_BYTES for block in range(self.COUNT)],
                sizes=[self.BLOCK_BYTES] * self.COUNT,
                count=self.COUNT,
                type=ctx.bm.BmCopyType.L2G,
                flags=0,
            )
            assert ret == 0, f"copy_data_batch D2GD failed, ret={ret}"
            ctx.npu.synchronize()

        ctx.step("copy completion synchronization")
        ctx.sync()
        for block, values in enumerate(self.expected):
            if ctx.rank == 0:
                label = "unchanged source"
                ctx.step(f"verify {label} block={block}")
                actual = self.buffers[block].cpu()
            else:
                label = "destination"
                ctx.step(f"read owner HBM block={block}")
                actual = ctx.torch.empty_like(values)
                ret = ctx.handle.copy_data(
                    src_ptr=self.owner_gva + block * self.BLOCK_BYTES,
                    dst_ptr=actual.data_ptr(),
                    size=self.BLOCK_BYTES,
                    type=ctx.bm.BmCopyType.G2H,
                    flags=0,
                )
                assert ret == 0, f"owner HBM readback failed, block={block}, ret={ret}"
                ctx.npu.synchronize()
            helpers.verify(ctx, actual, values, block, label)
        ctx.step("verification synchronization")
        ctx.sync()

    def teardown(self, ctx):
        self.registered, errors = helpers.unregister_buffers(ctx, self.registered)
        if errors:
            self.owned_npu = self.registered
            self.buffers = [view for _, view in self.registered]
            raise RuntimeError("; ".join(errors))
        self.owned_npu.clear()
        self.buffers.clear()
        self.expected.clear()
