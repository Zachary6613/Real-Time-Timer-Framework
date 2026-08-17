# Real-Time Timer Framework

**内核态实时定时 + 用户态任务管理** 的高精度定时器框架。

基于 hrtimer 实现，采用 Kernel Module (`.ko`) + Static Library (`.a`) + Shared IOCTL Protocol 的三层架构，将实时定时机制与业务逻辑解耦。既保证微秒级定时精度，又保持用户态开发的灵活性。

---


## 架构概览

```
用户态应用程序
  │
  ├── Timer Manager (独立线程)
  │     poll → read event → dispatch 回调
  │     回调注册 / 分频调度 / CPU 绑定
  │
  ├── librt_timer.a (静态库)
  │     封装 IOCTL 接口
  │     定时器生命周期管理 (create/start/stop/destroy)
  │     两种调度后端: MULTI (独立 hrtimer) / MERGED (合并分频)
  │
  ├── 系统调用: open / ioctl / poll / read
  │
  └── /dev/rt_timer (设备文件, 权限 0666)
        │
内核态 rt_timer.ko
      hrtimer 高精度周期/单次定时
      位图数组管理 256 个定时器槽位
      per-open-fd 事件环形缓冲区
      waitqueue 阻塞唤醒 + SIGIO 信号通知
```

### 数据流

```
hrtimer 到期 (硬中断上下文)
  │
  ├── spin_lock → 推入 per-open-fd 环形缓冲区
  ├── wake_up_interruptible()    唤醒 poll/read 等待者
  ├── kill_fasync(SIGIO)         发送异步信号
  │
  ▼
Timer Manager 线程被唤醒
  │
  ├── poll() 返回 POLLIN
  ├── read() 取出 struct rt_timer_event
  │
  ├── [MULTI 模式]  根据 timer_id 查找回调 → 执行
  └── [MERGED 模式]  tick 计数分频 → 命中则执行回调
```

---

## 性能指标

测试条件: 100us 周期 (10kHz), 30000 样本, CPU 隔离核心绑定

| 指标 | MULTI 模式 | MERGED 模式 |
|------|:----------:|:-----------:|
| 内核→回调典型延迟 | 1-3 us | 1-3 us |
| Std deviation | 1.22 us | 0.87 us |
| P50 (中位数) | ~0 us | ~0 us |
| P90 | 0.18 us | 0.22 us |
| P99 | 2.11 us | 1.68 us |
| P99.9 | 5.86 us | 8.15 us |
| Peak-Peak 范围 | 200 us | 89 us |
| \|mean\| + 3σ | 3.65 us | 2.60 us |

> 不绑定 CPU 时 Std dev 约 2.7-3.4us，绑定隔离核后降至 0.9-1.2us。
>
> 详细测试方法见 [Jitter 测试]章节。

---

## 环境要求

- Linux 内核: 3.x+ (hrtimer 基础设施)，推荐 5.x+ 或 RT 内核
- 编译器: gcc + Linux 内核头文件 (编译内核模块需要)
- 系统权限: 加载内核模块需要 root 权限

---

## 编译与安装

### 1. 克隆并编译

```bash
git clone <repo-url> real-time-timer
cd real-time-timer

# 编译内核模块 + 用户态库
make all

# 或分别编译
make kernel       # 仅内核模块 rt_timer.ko
make user_lib     # 仅用户态库 librt_timer.a
make test         # 编译测试程序 (依赖 user_lib)
```

### 2. 安装内核模块

```bash
# 加载模块
sudo make install

# 验证
ls -la /dev/rt_timer    # 应显示 crw-rw-rw- 设备
dmesg | tail            # 应有 "rt_timer: module loaded"

# 卸载模块
sudo make remove
```

### 3. 运行测试

```bash
make test
./test/test_basic               # 基础功能测试
./test/test_manager multi       # MULTI 模式集成测试
./test/test_manager merged      # MERGED 模式集成测试
./test/test_jitter merged 5000  # 抖动测试 (5000 样本)

# 绑定 CPU 隔离核测试
./test/test_jitter merged 10000 4   # Manager 绑定到 CPU4
```

### 4. 清理

```bash
make clean
```

---

## 集成到自己的项目

### 方式一：Makefile 引用 (推荐)

在你的项目 Makefile 中：

```makefile
RT_TIMER_DIR = /path/to/real-time-timer

CFLAGS  += -I$(RT_TIMER_DIR)/include
LDFLAGS += -L$(RT_TIMER_DIR)/user_lib -lrt_timer -lpthread

# 确保 librt_timer.a 已编译
$(RT_TIMER_DIR)/user_lib/librt_timer.a:
	$(MAKE) -C $(RT_TIMER_DIR) user_lib
```

### 方式二：直接编译

```bash
gcc -I/path/to/real-time-timer/include \
    -o my_app my_app.c \
    /path/to/real-time-timer/user_lib/librt_timer.a \
    -lpthread
```

### 方式三：复制文件到你项目

只需 3 个文件:

```bash
cp real-time-timer/include/rt_timer.h         my_project/include/
cp real-time-timer/include/rt_timer_ioctl.h   my_project/include/
cp real-time-timer/user_lib/librt_timer.a     my_project/lib/

# 编译
gcc -Imy_project/include -o my_app my_app.c \
    -Lmy_project/lib -lrt_timer -lpthread
```

### 运行时的前提

目标机器上必须先加载内核模块:

```bash
sudo insmod rt_timer.ko
```

程序启动时检查:

```c
if (access("/dev/rt_timer", F_OK) < 0) {
    fprintf(stderr, "rt_timer.ko not loaded, run: sudo insmod rt_timer.ko\n");
    exit(1);
}
```

---

## API 参考

### 初始化与反初始化

```c
// 初始化配置
typedef struct {
    enum rt_timer_sched_mode sched_mode;   // MULTI / MERGED
    enum rt_clock_type       clock_type;   // MONOTONIC / REALTIME / BOOTTIME
    int                      cpu_affinity; // -1=不绑定, >=0=CPU编号
} rt_timer_init_attr_t;

#define RT_TIMER_INIT_ATTR_DEFAULT { RT_TIMER_SCHED_MULTI, RT_CLOCK_MONOTONIC, -1 }

int  rt_timer_init(const rt_timer_init_attr_t *attr);  // NULL = 默认值
void rt_timer_fini(void);
```

### 定时器属性

```c
typedef struct {
    enum rt_timer_mode  mode;          // ONESHOT / PERIODIC
    enum rt_clock_type  clock_type;    // MONOTONIC / REALTIME / BOOTTIME
    uint64_t            interval_ns;   // 间隔 (纳秒)
    rt_timer_callback_t callback;      // 触发回调
    void               *user_data;     // 回调用户参数
} rt_timer_attr_t;
```

### 定时器生命周期

```c
int rt_timer_create(const rt_timer_attr_t *attr, rt_timer_handle_t **handle);
int rt_timer_start(rt_timer_handle_t *handle);
int rt_timer_stop(rt_timer_handle_t *handle);
int rt_timer_pause(rt_timer_handle_t *handle);
int rt_timer_resume(rt_timer_handle_t *handle);
int rt_timer_set(rt_timer_handle_t *handle, uint64_t interval_ns, enum rt_timer_mode mode);
int rt_timer_destroy(rt_timer_handle_t **handle);
```

### 回调调度

```c
// 回调函数签名
typedef void (*rt_timer_callback_t)(uint32_t timer_id,
                                    uint64_t trigger_time_ns,  // 内核触发硬件时间戳
                                    uint64_t sequence,         // 触发序列号
                                    void *user_data);

// 启动 Timer Manager 分发线程 (poll + read + dispatch 循环)
int  rt_timer_manager_run(void);
void rt_timer_manager_stop(void);
```

### 查询与工具

```c
int    rt_timer_get_status(rt_timer_handle_t *handle, struct rt_timer_status *status);
int    rt_timer_get_max_count(void);
double rt_timer_nanos_to_sec(uint64_t ns);
uint64_t rt_timer_sec_to_nanos(double sec);
```

### 返回值约定

所有 `int` 返回值的函数: **0 成功, -1 失败**，`errno` 被设置。

---

## 调度模式

### MULTI 模式 (默认)

每个定时器对应一个独立的内核 `hrtimer`。

- 优势: 每个定时器独立触发，互不干扰，精度最高
- 代价: N 个定时器 = N 个内核 hrtimer，内核中断次数多
- 适用: 定时器数量少 (<10)，对精度要求极高的场景

### MERGED 模式

所有周期定时器合并为一个内核 `hrtimer` (GCD 频率)，在用户态通过计数分频触发各回调。

- 优势: 只占用 1 个内核 hrtimer，大幅降低内核中断次数，CPU 占用更低
- 代价: 回调触发有 `±GCD/2` 的理论最大偏移
- 适用: 定时器数量多 (>10)，或对 CPU 占用敏感的场景

实际测试中 (30000 样本, 绑核)，MERGED 模式的 Std dev 0.87us 反而优于 MULTI 的 1.22us，因为内核中断减少后调度干扰更小。

---

## CPU 亲和性绑定

Timer Manager 线程支持绑定到指定 CPU，配合 Linux CPU 隔离效果最佳。

### 查看系统隔离核心

```bash
cat /sys/devices/system/cpu/isolated
# 输出示例: 4-7
```

### 程序内绑定

```c
rt_timer_init_attr_t attr = {
    .sched_mode   = RT_TIMER_SCHED_MERGED,
    .clock_type   = RT_CLOCK_MONOTONIC,
    .cpu_affinity = 4,   // Manager 线程绑定到 CPU4
};
rt_timer_init(&attr);
```

### 命令行测试

```bash
./test/test_jitter merged 10000      # 不绑定
./test/test_jitter merged 10000 4    # 绑定 CPU4
```

---

## 完整使用示例

### 基础用法：单个周期定时器

```c
#include "rt_timer.h"
#include <stdio.h>
#include <unistd.h>

void my_cb(uint32_t id, uint64_t t_ns, uint64_t seq, void *ud) {
    printf("timer %u triggered #%llu\n", id, (unsigned long long)seq);
}

int main(void) {
    rt_timer_handle_t *h = NULL;

    // 初始化 (默认 MULTI 模式, 不绑定 CPU)
    rt_timer_init(NULL);

    // 创建 100ms 周期定时器
    rt_timer_attr_t attr = {
        .mode        = RT_TIMER_MODE_PERIODIC,
        .clock_type  = RT_CLOCK_MONOTONIC,
        .interval_ns = 100000000,   // 100ms
        .callback    = my_cb,
    };
    rt_timer_create(&attr, &h);

    // 启动分发线程
    rt_timer_manager_run();

    // 启动定时器
    rt_timer_start(h);

    sleep(5);

    // 清理
    rt_timer_stop(h);
    rt_timer_destroy(&h);
    rt_timer_fini();
    return 0;
}
```

### 高级用法：MERGED 模式 + CPU 绑定 + 多定时器

```c
#include "rt_timer.h"
#include <stdio.h>
#include <unistd.h>

static void cb_100ms(uint32_t id, uint64_t t_ns, uint64_t seq, void *ud) {
    static int cnt = 0;
    printf("[100ms] seq=%llu\n", (unsigned long long)seq);
    if (++cnt >= 5) *(volatile int *)ud = 1;  // 通知退出
}

static void cb_250ms(uint32_t id, uint64_t t_ns, uint64_t seq, void *ud) {
    printf("[250ms] seq=%llu\n", (unsigned long long)seq);
}

int main(void) {
    rt_timer_handle_t *h1 = NULL, *h2 = NULL;
    volatile int done = 0;

    // 配置: MERGED 模式, 绑定 CPU4
    rt_timer_init_attr_t init = {
        .sched_mode   = RT_TIMER_SCHED_MERGED,
        .clock_type   = RT_CLOCK_MONOTONIC,
        .cpu_affinity = 4,
    };
    rt_timer_init(&init);

    // GCD = 50ms, timer1 每 2 tick, timer2 每 5 tick
    rt_timer_create(
        &(rt_timer_attr_t){
            .mode = RT_TIMER_MODE_PERIODIC,
            .interval_ns = rt_timer_sec_to_nanos(0.1),   // 100ms
            .callback = cb_100ms, .user_data = (void *)&done,
        }, &h1);
    rt_timer_create(
        &(rt_timer_attr_t){
            .mode = RT_TIMER_MODE_PERIODIC,
            .interval_ns = rt_timer_sec_to_nanos(0.25),  // 250ms
            .callback = cb_250ms,
        }, &h2);

    rt_timer_manager_run();
    rt_timer_start(h1);
    rt_timer_start(h2);

    while (!done) usleep(100000);

    rt_timer_stop(h1); rt_timer_stop(h2);
    rt_timer_destroy(&h1); rt_timer_destroy(&h2);
    rt_timer_fini();
    return 0;
}
```

编译:

```bash
gcc -I/path/to/include -o my_app my_app.c \
    -L/path/to/user_lib -lrt_timer -lpthread
```

---

## IOCTL 协议

设备路径: `/dev/rt_timer`，权限 `0666`。

| 命令 | 号 | 方向 | 参数类型 | 描述 |
|------|:--:|:----:|----------|------|
| `RT_TIMER_IOC_CREATE` | 1 | IOWR | `struct rt_timer_create_params` | 创建定时器 |
| `RT_TIMER_IOC_START` | 2 | IOW | `uint32_t` | 启动定时器 |
| `RT_TIMER_IOC_STOP` | 3 | IOW | `uint32_t` | 停止定时器 |
| `RT_TIMER_IOC_PAUSE` | 4 | IOW | `uint32_t` | 暂停定时器 |
| `RT_TIMER_IOC_RESUME` | 5 | IOW | `uint32_t` | 恢复定时器 |
| `RT_TIMER_IOC_SET` | 6 | IOW | `struct rt_timer_set_params` | 修改参数 |
| `RT_TIMER_IOC_STATUS` | 7 | IOWR | `struct rt_timer_status` | 查询状态 |
| `RT_TIMER_IOC_DESTROY` | 8 | IOW | `uint32_t` | 销毁定时器 |
| `RT_TIMER_IOC_MAX_COUNT` | 9 | IOR | `uint32_t` | 最大定时器数 |
| `RT_TIMER_IOC_ASYNC` | 10 | IO | - | 异步通知触发 |

### 事件结构 (通过 read 获取)

```c
struct rt_timer_event {
    uint32_t timer_id;
    uint64_t trigger_time_ns;    // 硬件时间戳 (ns)
    uint64_t sequence;           // 本定时器触发序号
};
```

### 内核特性

- 最大定时器数: 256 (可通过 `MAX_TIMERS` 重编译调整)
- 事件环形缓冲区: 64 槽位 (每个 open fd 独立)
- 支持时钟源: `CLOCK_MONOTONIC` / `CLOCK_REALTIME` / `CLOCK_BOOTTIME`
- 通知方式: `poll()` / 阻塞 `read()` / `SIGIO` 信号

---

## Jitter 测试

内置 `test_jitter` 程序可以测量 100us 定时器的实际触发抖动。

```bash
# 用法
./test/test_jitter [multi|merged] [samples] [cpu]

# 示例
./test/test_jitter merged 50000         # 5 万样本, 无绑定
./test/test_jitter merged 50000 4       # 5 万样本, 绑定 CPU4
./test/test_jitter multi 50000 4        # MULTI 模式 + 绑定 CPU4
```

输出包括: 均值、标准差、P50/P90/P99/P99.9 百分位、Peak-Peak 范围。

---

## 项目结构

```
├── Makefile                   顶层构建入口
│
├── include/                   公共头文件 (库使用者只需此目录)
│   ├── rt_timer_ioctl.h       IOCTL 协议 (内核/用户共享)
│   └── rt_timer.h             用户态 API 头文件
│
├── kernel_module/             内核模块
│   ├── Makefile               内核模块构建
│   └── rt_timer_core.c        hrtimer + 资源管理 + 事件通知
│
├── user_lib/                  用户态静态库
│   ├── Makefile               静态库构建
│   ├── rt_timer_lib.c         内核封装 + Timer Manager
│   └── librt_timer.a          编译产物
│
└── test/                      测试用例
    ├── Makefile
    ├── test_basic.c           基础功能测试
    ├── test_manager.c         集成测试 (multi/merged)
    └── test_jitter.c          抖动测试 + 百分位统计
```

---

## License

[MIT](LICENSE)