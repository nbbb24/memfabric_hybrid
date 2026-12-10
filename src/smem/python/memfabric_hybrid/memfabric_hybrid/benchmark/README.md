# mfcli benchmark

测量配对 rank 之间的传输带宽，默认使用 BM 共享内存池；`mfcli benchmark trans` 使用 Trans 注册缓冲区。
默认模式下可见的卡两两配对，每次复制都访问**对端 rank** 的内存。需要在 NPU 环境下运行。

命令格式：`mfcli benchmark [bm|trans] [参数]`，默认 BM。

## 方向命名

一个方向写成“本地缓冲区 → 对端内存”或“对端内存 → 本地缓冲区”，`r` 表示对端 rank。

- `D` = 本地 HBM，`H` = 本地主机内存；`rD` = 对端 HBM，`rH` = 对端 DRAM。
- 写方向 4 个：`D2rD`、`D2rH`、`H2rD`、`H2rH`；读方向 4 个：`rD2D`、`rH2D`、`rD2H`、`rH2H`。
- BM 默认跑全部 8 个方向；Trans 默认只测 `D2rD`、`D2rH`、`rD2D`、`rH2D`，可用 `--direction all` 测全部方向。
  写方向由前一半卡发起，读方向由后一半卡发起，同一对卡轮流当发起端。

## 准备

安装 NPU 固件驱动和 CANN，并配置 CANN 环境变量
（[环境安装参考](https://www.hiascend.com/document/detail/zh/CANNCommunityEdition/81RC1alpha002/softwareinst/instg/instg_0000.html)、
[固件驱动下载](https://www.hiascend.com/hardware/firmware-drivers/community)）。
安装匹配的 torch/torch_npu，并配置所选协议的设备网络。

编译安装：

```bash
bash script/build_and_pack_run.sh --build_mode RELEASE --build_python ON --xpu_type NPU
bash output/memfabric_hybrid-*_linux_*.run --install-path="$HOME/mf-benchmark"
source "$HOME/mf-benchmark/memfabric_hybrid/set_env.sh"
```

使用 `device_urma`，或使用 Trans SDMA 的 Host 方向时，还需执行一次 `mfcli kernel install`。
跨机测试时两台机器用相同版本的源码和安装包。

## 单机

```bash
mfcli benchmark                                        # 全部可见卡，8 个方向，16K-2M
mfcli benchmark --device 0,1                           # 只用 0、1 两张卡
mfcli benchmark --direction D2rD,rD2D --block-size 2M  # 指定方向和块大小
mfcli benchmark --protocol sdma --device 0,1 --direction D2rD,rD2D --block-size 2K:2M  # A3 默认由 AICPU 下发 SDMA
mfcli benchmark trans  # 默认4方向，16K-8M
mfcli benchmark trans --transfer-size 256M
mfcli benchmark trans --direction d2rd,rd2d --block-size 8M --batch-size 1500
```

卡数为奇数时使用前 2⌊N/2⌋ 张，启动信息会列出未使用的卡。
未设置可见卡环境变量时，自动枚举优先累计 `npu-smi info -l` 的 `Chip Count`；A3 的 8 个双芯片板号对应 16 个设备。
卡按选择顺序分成前后两组，再按组内顺序配对；例如四个 rank 配成 `0↔2`、`1↔3`。
`--device` 使用逻辑卡号；例如 `ASCEND_RT_VISIBLE_DEVICES=2,5` 时，`--device 0,1` 对应物理卡 2、5。

## BM standalone 模式

分层协议 `host_shm:device_rdma`（A2）和 `host_shm:device_urma`（A5）启用 BM standalone 部署。
每台机器启动一个提供 DRAM 的 Provider，每张选中的 NPU 启动一个 Proxy。
支持单卡和奇数张卡。每个 Proxy 使用独立的 DRAM 分片，支持 `D2rH`（写）和 `rH2D`（读）。

```bash
mfcli benchmark bm --protocol host_shm:device_rdma --device 0
mfcli benchmark bm --protocol host_shm:device_urma --ip "tcp://<A_IP>:12060" --device 0-2
```

第一条命令通过 HOST_SHM 访问本机 Provider。第二条命令在两台机器各执行一次，两端选卡数量须相同。
两端 Proxy 轮流向对端 Provider 发起 D2rH 和 rH2D，拥有 --ip 的一端汇总双侧平均带宽。
用两个容器模拟两台机器时，须为每个容器配置独立且互通的网络地址，确保两端均可访问 A 的存储和同步端口。

## 跨机

两台机器执行**同一条命令**，`--ip` 填其中一台（记作 A）的地址：

```bash
mfcli benchmark --ip "tcp://<A_IP>:12060" --device 0,1
```

将 `<A_IP>` 替换为 A 机的可达地址，确保配置存储端口 12060 和同步端口 12061 对另一台可达。
A 机托管配置存储并发起写方向，另一台发起读方向。A 机最终打印完整结果，另一台只打印自己发起的方向。
两边的后端、选卡数量、协议、方向、块大小、批量和复制/预热次数必须一致；物理卡号、本机 NIC 和日志开关可不同。
配置不一致会在初始化 BM 和加入池之前报 `configuration mismatch` 并退出。
先启动哪台都可以；另一台先启动且无法连接 A 的同步端口时，会提示 `Waiting for <IP>`。

Trans 两端执行 `mfcli benchmark trans --ip "tcp://<A_IP>:12060"`。
默认自动选择本机 IP，多网卡时可指定 `--local-ip <本机IP>`；两端还需放通引擎自动分配的控制端口。

## 参数

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `--backend` | `bm` | 兼容写法，推荐 `benchmark bm/trans`；两端后端必须一致 |
| `--local-ip` | 按路由选择 | 仅 Trans：本机可绑定、对端可达的控制 IP；与传输 NIC 分开 |
| `--direction` | BM：`all`；Trans：上述4方向 | `all`、`write`、`read`，或逗号列表如 `D2rD,rD2D`，不区分大小写 |
| `--device` | 全部可见卡 | 要使用的卡，如 `2,3` 或 `0-3,6`；卡号是 `ASCEND_RT_VISIBLE_DEVICES` 下的序号 |
| `--block-size` | BM：`16K:2M`；Trans：`16K:8M` | 单值 `2M`、列表 `4K,64K,1M`，或倍增区间 `16K:8M`；任意正值，上限 1G |
| `--batch-size` | 自动 | 每次复制的块数；与显式 `--transfer-size` 互斥 |
| `--transfer-size` | `128M` | 每批目标字节数，支持K/M/G；batch=目标字节数÷块大小向下取整，最小1；实际传输量为block×batch |
| `--copy-count` | `5` | 计时的批量复制次数，必须为正数 |
| `--warmup-count` | `5` | 不计时的预热次数，可以为 0 |
| `--protocol` | `auto` | 按机型自动选择：A2 为 `device_rdma`，A3 为 `sdma`，A5 为 `device_urma`。也可显式指定 `sdma`、`device_rdma`、`device_urma`、`host_rdma`、`host_urma`、`host_tcp`。BM standalone 使用 `host_shm:device_rdma` 或 `host_shm:device_urma` |
| `--ip` | `tcp://127.0.0.1:12050` | 配置存储地址，跨机时填 A 机地址；端口 +1 用于同步 |
| `--nic`（兼容 `--rdma`） | `tcp://0.0.0.0:10005` | 本机传输 NIC 地址；host 协议跨机时需填本机可达的 NIC IP，与两端相同的 `--ip` 不同 |
| `--group` | 自动 | 一般不需要。默认按 `--ip` 是否属于本机判断；同一台机器起两条命令时用 `0`/`1` 区分 |
| `--log [0-3]` | 省略时仅 ERROR、FATAL | 0 DEBUG、1 INFO、2 WARN、3 ERROR。单写 `--log` 等同于 `--log 2`。显式指定时使用 MF 原生输出，包含 TRACE 和原生 PID/TID。 |
| `--result FILE` | 关闭 | 运行成功后将完整结果写入 UTF-8 JSON 文件，目录须已存在 |

## 保存基线结果

```bash
mfcli benchmark bm --device 0,1 --block-size 2M --result output.json
```

BM 和 Trans 使用同一格式。单机由本次命令写入，双端由 group 0 写入完整结果。
新文件准备完成后替换目标；运行或写入失败时应检查退出码，已有文件可能来自上次成功运行。

| JSON v5 字段 | 含义 |
| --- | --- |
| `schema_version`、`created_at` | 整数版本 5、UTC ISO 8601 生成时间 |
| `environment` | 写文件节点的机型、HDK、CANN 和 MF 版本。`source_sha` 来自已安装 MF 包的 VERSION 文件，标识构建该包的 Git 提交。无法取得的版本写为 `null` |
| `requested` | 解析后的负载选项，保留自动协议和未指定的可选值 |
| `parameters` | 生效的协议、方向、块大小（字节）、每块对应的 batch、复制与预热次数、rank 布局等；网络地址由运行节点提供 |
| `matrix` | 每个实际方向及块大小一行，包含 `direction`、`block_size_bytes`、`bandwidth_gbps`（卡对平均带宽，十进制 GB/s），保存未取整数值 |

v5 用 `requested` 记录命令解析后的选项，用 `parameters` 记录实际生效的测试配置。`parameters.pair_count` 记录本次运行的卡对数，适用于全部矩阵单元；归档省略具体卡对映射。

## 读结果

下面为表格格式示例，数值不代表特定硬件的性能：

```text
| Block | D2rD(GB/s) | D2rH(GB/s) | ... |
| 2M    | 23.776     | 20.727     | ... |
```

- 每格是同一方向、同一块大小下**各对卡带宽的算术平均值**，不是整机合计。1 GB 按 10^9 字节计算。
- 计时窗口只包含 `--copy-count` 次批量复制；Trans 集中提交后轮询所有未完成批次，全部完成时结束计时。每个批次使用独立地址，每端每种内存需要容纳最大单批字节数乘以 `--copy-count`。准备数据、预热、跨 rank 屏障和校验在计时窗口之外。
- 每个方向都会校验数据，有错误字节就判失败。退出码 0 表示全部通过，非 0 表示有失败，失败原因见 ERROR 日志。
- 预热后会重置目标或接收缓冲区，避免预热数据掩盖正式复制未生效的问题；写方向通过回读对端数据校验，读方向直接校验接收数据。

## 注意

- Trans 在本组批次提交完毕后开始计算完成等待时限，取 10 秒与本组总字节数除以 64 MiB/s 两者中的较大值。时限随本次提交的数据量调整，建链和预热按单批计算。

- host 协议（`host_rdma`、`host_urma`、`host_tcp`）不能访问对端 HBM，只能选 `*2rH` 和 `rH2*` 方向。
- A3 上本端 buffer 在 device 的同步 G2G 拷贝默认由 AICPU 下发 SDMA（需先 `mfcli kernel install`）；本端在 host 的四个方向走 staging（D2H/H2D + SDMA）路径。
- 不加 `--log` 时只打印 ERROR 及以上级别的底层日志。`--log 0` 配合默认的 8 方向 16K-2M 会产生很大的日志量，建议只配合单个方向和单个块大小使用。
- 默认端口 12050 被占用时，用 `--ip` 换一个端口。
- 自动协议选择仅依据机型，不会检查互联拓扑或在失败后切换协议；无法识别机型时需显式指定 `--protocol`。
- BM 每个 rank 的 DRAM 池至少为 4 GiB，随最大测试 payload 按整 GiB 扩容；HBM 池容量按测试数据量自动推导。
- BM/Trans 的 `块大小 × batch` 和 `--transfer-size` 上限均为 20 GiB；Trans 每个 rank 的每种内存缓冲区（最大单批字节数 × `--copy-count`）也以 20 GiB 为上限；实际运行需有足够内存，Trans SDMA Host 池按 GiB 分配。
- K/M/G按1024进制解析（KiB/MiB/GiB），如`8MB`与`8M`相同；带宽GB/s仍按10^9字节计算。
- Trans 支持 `sdma`、`device_rdma`、`device_urma`、`host_rdma`，使用一对一批量传输。

## 比较带宽基线

在当前工作目录执行下列命令。第一条比较两份已有的 v5 JSON，第二条在本机按基线参数复跑并保存新结果。

```bash
mfcli benchmark compare --base base.json --current current.json --display both
mfcli benchmark compare --base base.json --result current.json
```

默认显示相对基线的带宽变化百分比。用 `--display delta` 查看 GB/s 差值，或用 `both` 同时显示两者。矩阵之后逐项列出达到回退阈值的可比测点，包含块大小、方向、有效 batch、基线和当前带宽及变化百分比。默认阈值为 5%，下降恰好达到阈值也算回退，可通过 `--threshold` 调整。

比较时核对硬件代际、后端、协议、rank 和卡对数量、计时及预热次数，并按块大小匹配有效 batch。缺失或不可比的方向和块大小显示 `/`。软件版本可以不同。A5 标准报告无法确认平台子型和网络子协议。

退出码 0 表示基线测点完整且通过，1 表示基线测点完整且 D2rD、rD2D、D2rH、rH2D 中至少一个方向发生回退，2 表示不可比、输入错误或复跑失败。汇总中的 `regressions` 为上述四个方向达到阈值的测点数，`drops` 为全部方向达到阈值的测点数。新结果独有的测点不计入回退。跨机测试请分别归档后用 `--current` 离线比较；单机复跑使用基线实际生效的协议、方向、块大小及 batch 模式。启动 worker 前核对本机硬件代际、rank 数和各块大小的有效 batch，配置不符时退出 2。可用 `--device`、`--nic` 和 `--local-ip` 指定本机参数。
