# ACC OFFLOAD

## ACC OFFLOAD接口

### 多实例调用

`offload.Offload()` 创建独立的 offload 对象。对象的 `initialize`、`uninitialize`、`malloc`、`free`、
`get_dva`、`empty`、`sparse_copy`、`group_pack_copy`、`kv_exchange_copy`、`register_entry_table` 和
`entry_gather` 与下述模块级接口使用相同的参数，无需传递实例句柄。
除实例 `free` 返回状态码外，返回值与模块级接口一致。
实例还提供 `host_register` 和 `host_get_device_pointer`，直接使用LOCAL或SHARED内存池。

```python
from memfabric_hybrid import offload

pool_a = offload.Offload()
pool_b = offload.Offload()
config_a.store_url = "tcp://127.0.0.1:8500"
config_b.store_url = "tcp://127.0.0.1:8501"
assert pool_a.initialize(config_a) == 0
assert pool_b.initialize(config_b) == 0
tensor_a = pool_a.empty([512, 1])
tensor_b = pool_b.empty([512, 1])
```

原有 `offload.initialize(config)` 等调用仍操作默认实例，默认实例与显式创建的实例相互独立。
实例也提供 `OffloadConfig`、`Scene`、`Executor` 和 `OFFLOAD_FLAG_GIANT_PAGE`，可以将原有代码中的 `offload`
变量替换为实例后继续使用。`OffloadConfig.executor` 默认使用 MTE。

LOCAL要求GB对齐后的 `alloc_size` 与 `reserve_size` 相等；SHARED以 `reserve_size` 作为各rank一致的槽位步长，
按本rank的 `alloc_size` 分配物理内存。SHARED的不同实例必须使用不同的 `store_url`，同一实例各rank使用相同URL。

### 自动编号的共享池

显式 `Offload` 实例可先调用 `join`，复用 ConfigStore 的自动编号能力，
不需要应用建立 Python TCPStore、指定 rank 或按 Host 排列 rank。

```python
rank, owners = pool.join(config, contribute, identity, timeout_seconds=1800)
# 根据 len(owners) 计算每个贡献者的表分片大小。
config.reserve_size = slot_bytes
config.alloc_size = slot_bytes if contribute else 0
assert pool.initialize(config) == 0
# 将权重写入 pool.malloc 返回的本地 DRAM 后：
assert pool.synchronize("table/0", error="") == 0
```

`config` 必须设置 `scene=SHARED`、`device_id`、`store_url`、`world_size` 和所需的 `executor`。
`join` 返回本进程的池 rank 及按 rank 升序排列的贡献者列表，后续 `initialize` 使用已分配的编号。
`rank_id`、`local_world_size` 无需由应用设置。贡献者必须分配非零内存，消费者必须设置 `alloc_size=0`；
所有成员的 `reserve_size` 仍需一致。`join` 不分配数据池，允许应用在获知贡献者数量后确定分片大小。

`identity` 是不透明的非空字符串，所有成员必须相同；应用应将布局、数据类型及不可变 checkpoint
标识包含在其中。MemFabric 在分配数据池前校验它，不读取或计算模型权重的哈希。
`timeout_seconds` 默认 1800 秒，控制成员和后续控制面同步等待；慢启动场景可显式增大。
它是每次操作的等待超时，不是整个服务启动期限，框架的引擎启动超时也应相应配置。

`synchronize(tag, error="")` 在图外调用。所有成员按相同顺序使用相同 tag；任一成员报告非空 error，
所有成员均返回失败，并在原生日志中记录失败 rank。重复 tag 使用新的同步轮次。
初始化或校验失败后可调用 `uninitialize` 释放已建立的控制面；不需要先成功分配内存。

池成员与贡献者在本次初始化期间固定。成员退出、贡献者重启后，需要协调重建池；不支持透明重入或在线扩缩容。
A2 每个参与 Host/PID namespace 至少需要两个不同 NPU 的 worker；本机 peer 由实际 Host/设备信息识别，
不要求 rank 连续，也不要求各 Host 的 worker 数量相同。

### 1. 初始化/退出接口

#### initialize

初始化offload运行环境。

```python
def initialize(config: OffloadConfig) -> int
```

|参数/返回值|含义|
|-|-|
|config|OffloadConfig对象，初始化配置|
|返回值|成功返回0，其他为错误码|

#### uninitialize

退出offload运行环境。

```python
def uninitialize() -> None
```

### 2. 内存分配/释放

#### malloc

从offload内存池分配host内存。

```python
def malloc(size, flags = 0) -> int
```

|参数/返回值|含义|
|-|-|
|size|分配内存大小，单位字节|
|flags|预留参数|
|返回值|成功返回非0地址，失败返回0|

#### free

释放由malloc分配的内存。

```python
def free(ptr, flags = 0) -> None
```

|参数/返回值|含义|
|-|-|
|ptr|malloc返回的地址|
|flags|预留参数|

实例接口签名为 `pool.free(ptr, flags=0) -> int`：成功返回0，非法地址、非分配块首地址、重复释放或未初始化时返回错误码。
模块级 `offload.free` 继续返回 `None`。释放只归还池内块，底层整池在 `uninitialize` 时释放。

#### host_register（仅实例接口）

```python
def host_register(ptr: int) -> int
```

|参数/返回值|含义|
|-|-|
|ptr|本实例本rank实际分配的池范围内的host地址，允许块内偏移|
|返回值|成功返回0，未初始化或地址不在本实例本rank池内时返回错误码|

整池在 `initialize` 时已完成映射，此接口只做幂等的池内地址检查，不注册外部内存，也不记录逐块注册状态。
SHARED场景下此接口不做集合通信，各rank无需对齐调用次数。未分配或已归还的池内地址也能通过范围检查，
但这不代表调用者拥有该地址对应的分配块。

#### host_get_device_pointer（仅实例接口）

```python
def host_get_device_pointer(ptr: int) -> int
```

|参数/返回值|含义|
|-|-|
|ptr|本实例本rank实际分配的池范围内的host地址，允许块内偏移|
|返回值|成功返回设备地址，失败返回0|

此接口与实例 `get_dva` 使用相同的地址校验和转换，不要求先调用 `host_register`。
SHARED的槽位中未实际分配的尾部、其他rank以及其他实例的地址均不接受。
LOCAL的设备地址可能与host地址不同，调用方应使用返回值。

#### empty

从offload内存池分配内存并返回torch.Tensor。

```python
def empty(sizes, dtype = None, pin_memory = False) -> torch.Tensor
```

|参数/返回值|含义|
|-|-|
|sizes|tensor形状|
|dtype|tensor数据类型，默认torch.bfloat16|
|pin_memory|预留参数|
|返回值|基于offload内存的torch.Tensor|

### 3. 稀疏拷贝

#### sparse_copy

批量稀疏拷贝（torch友好封装），在device上异步执行多个不连续地址间的数据拷贝。

```python
def sparse_copy(srcPtrs, dstPtrs, lenPtrs, sizePtr, deviceId) -> int
```

|参数/返回值|含义|
|-|-|
|srcPtrs|torch.Tensor，每个元素为源地址|
|dstPtrs|torch.Tensor，每个元素为目的地址|
|lenPtrs|torch.Tensor，每个元素为对应拷贝的字节数|
|sizePtr|torch.Tensor，包含一个元素表示任务数量|
|deviceId|torch.device，执行拷贝的设备|
|返回值|成功返回0，其他为错误码|

### 4. 常用类型

#### Scene枚举类

offload内存池场景枚举，通过 `offload.Scene` 访问。

```python
class Scene(Enum):
    LOCAL
    SHARED
```

|属性|含义|
|-|-|
|LOCAL|单卡本地DRAM内存池，每rank独占一份池|
|SHARED|多卡共享DRAM内存池|

#### Executor枚举类

`scene` 选择内存池的组织方式，`executor` 选择拷贝执行方式。

```python
class Executor(Enum):
    MTE = 0
    AICPU = 1
```

MTE 支持 LOCAL 和 SHARED。LOCAL + AICPU 在 A3 上使用 SDMA，在 A5 上使用 URMA。
使用 AICPU 的配置方式如下：

```python
config = offload.OffloadConfig()
config.scene = offload.Scene.LOCAL
config.executor = offload.Executor.AICPU
config.device_id = 0
config.reserve_size = 1 << 30
config.alloc_size = 1 << 30
```

详见 [AICPU 示例](https://gitcode.com/Ascend/memfabric_hybrid/blob/master/examples/kv_offload/aicpu_offload/README.md)。

#### OffloadConfig类

```python
class OffloadConfig:
    def __init__(self) -> None
```

|构造函数/属性|含义|
|-|-|
|构造函数|offload配置初始化|
|device_id属性|绑定的device id|
|reserve_size属性|预留DRAM内存池大小，单位字节，内部会向上对齐到GB|
|alloc_size属性|本地实际分配物理DRAM大小，单位字节，内部会向上对齐到GB。LOCAL场景需与reserve_size相等；SHARED场景支持按需传入|
|world_size属性|参与组网的rank数量（SHARED场景使用）|
|rank_id属性|本地rank id（SHARED场景使用）|
|scene属性|内存池场景，取值参考Scene枚举，默认LOCAL|
|executor属性|拷贝执行方式，默认Executor.MTE；Executor.AICPU支持LOCAL A3/A5、SHARED A2 RDMA及A5 URMA Engram|
|flags属性|默认0；OFFLOAD_FLAG_GIANT_PAGE仅适用于LOCAL + MTE|
|local_world_size属性|本机rank数；0表示world_size，必须整除world_size|
|store_url属性|SHARED共享池的store地址。同组rank一致，不同实例独立；为空时先读取ASCEND_MF_STORE_URL，再按设备组推导端口；A5 Shared AICPU 多 rank 要求显式 URL|
