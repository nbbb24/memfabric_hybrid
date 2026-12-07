# BM 拷贝集成测试

## 目录职责

- `config.py` 保存 DRAM 池和纯 HBM 池的配置，校验容量、设备和超时。
- `conftest.py` 解析命令行参数，只在 BM 用例执行时选择设备，并维护全运行失败状态。
- `bm_runtime.py` 管理延迟启动的双 worker BM 池。切换池类型前释放上一组 worker，运行结束或首次失败时释放当前 worker。
- `helpers.py` 提供 buffer 分配、注册清理、数据生成和校验。
- [`../ascend_devices.py`](../ascend_devices.py) 负责设备映射和选卡，BM 与 Trans 共用。
- `copy_data_batch/` 每个文件一个 pytest class。class 实现 `setup(ctx)`、`run(ctx)` 和 `teardown(ctx)`。
- `copy_data/` 每个文件一个 pytest class。class 实现 `setup(ctx)`、`run(ctx)` 和 `teardown(ctx)`。

## 运行

在 Linux Ascend 环境中，从仓库根目录运行。环境需要安装当前源码、CANN、torch、torch_npu 和 pytest。
`--bm-devices` 的行为见[设备选择](../README.md#设备选择)。

```bash
pytest test/integration/bm -v -s
```

单独运行 GH2L 用例：

```bash
pytest test/integration/bm/copy_data/test_copy_data_001.py -v -s
pytest test/integration/bm/copy_data_batch/test_copy_data_batch_001.py -v -s
```

池容量参数以字节为单位，超时参数以秒为单位，且必须为有限正数。以下参数值与 DRAM 用例的默认配置相同。
完整运行时先执行 DRAM 用例，再切换到纯 HBM 池。HBM 池为每个 rank 分配 1 GiB，DRAM 容量为 0。

```bash
pytest test/integration/bm -v -s --bm-protocol device_rdma \
  --bm-world-size 256 \
  --bm-local-dram-size $((1 << 30)) --bm-max-dram-size $((1 << 40)) \
  --bm-local-hbm-size 0 --bm-max-hbm-size 0 \
  --bm-setup-timeout 180 --bm-case-timeout 120 --bm-cleanup-timeout 60
```

## 添加用例

在对应目录中新增测试文件，并在普通 pytest `Test...` class 中实现 `setup(ctx)`、`run(ctx)` 和
`teardown(ctx)`。DRAM 用例调用 `dram_pool.run(type(self))`，纯 HBM 用例调用 `hbm_pool.run(type(self))`。
每个 class 的 setup、run 和 teardown 会在各自 worker 中执行。场景目录保留 `__init__.py`，
以区分不同场景下的同名测试模块。
