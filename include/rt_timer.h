/*
 * rt_timer.h - 用户态定时器库公共头文件
 *
 * 封装内核定时器接口，提供用户态友好的 API
 */

#ifndef _RT_TIMER_H_
#define _RT_TIMER_H_

#include <stdint.h>
#include <stddef.h>
#include "rt_timer_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 定时器回调函数类型 */
typedef void (*rt_timer_callback_t)(uint32_t timer_id,
                                    uint64_t trigger_time_ns,
                                    uint64_t sequence,
                                    void *user_data);

/* 定时器句柄 (用户态为不透明指针) */
typedef struct rt_timer_handle rt_timer_handle_t;

/**
 * rt_timer_sched_mode - 定时器调度模式
 * @RT_TIMER_SCHED_MULTI:  每个定时器独立占用一个内核 hrtimer，精度最高
 * @RT_TIMER_SCHED_MERGED: 所有定时器合并为一个内核 hrtimer (GCD 频率)，
 *                         在用户态通过计数分频触发各回调，CPU 占用更低
 */
enum rt_timer_sched_mode {
    RT_TIMER_SCHED_MULTI  = 0,
    RT_TIMER_SCHED_MERGED = 1,
};

/**
 * rt_timer_init_attr - 初始化配置
 * @sched_mode:   调度模式
 * @clock_type:   默认时钟类型 (merged 模式下所有定时器共用此时钟)
 * @cpu_affinity: Timer Manager 线程绑定的 CPU 编号。
 *                传 -1 表示不绑定 (系统调度)。
 *                传 >=0 则绑定到指定 CPU (如 4,5,6,7 分别对应隔离核心)。
 */
typedef struct {
    enum rt_timer_sched_mode sched_mode;
    enum rt_clock_type       clock_type;
    int                      cpu_affinity;   /* -1 = 不绑定, >=0 = 绑定到指定 CPU */
} rt_timer_init_attr_t;

#define RT_TIMER_INIT_ATTR_DEFAULT { \
    .sched_mode = RT_TIMER_SCHED_MULTI, \
    .clock_type = RT_CLOCK_MONOTONIC,   \
    .cpu_affinity = -1,                 \
}

/**
 * rt_timer_attr - 定时器属性
 */
typedef struct {
    enum rt_timer_mode  mode;         /* 单次/周期 */
    enum rt_clock_type  clock_type;   /* 时钟类型 (merged 模式下忽略，使用 init 时指定的时钟) */
    uint64_t            interval_ns;  /* 间隔 (纳秒) */
    rt_timer_callback_t callback;     /* 回调函数 (可为 NULL) */
    void               *user_data;    /* 用户数据 (传给回调) */
} rt_timer_attr_t;

/* --- 核心 API --- */

/**
 * rt_timer_init - 初始化定时器框架 (打开设备)
 * 在首次使用定时器前调用
 * @attr: 初始化配置，传 NULL 等价于 RT_TIMER_INIT_ATTR_DEFAULT
 * @return 0 成功, -1 失败 (errno 被设置)
 */
int rt_timer_init(const rt_timer_init_attr_t *attr);

/**
 * rt_timer_fini - 反初始化定时器框架 (关闭设备)
 * 销毁所有自动管理的定时器并关闭设备
 */
void rt_timer_fini(void);

/**
 * rt_timer_create - 创建定时器
 * @attr:    定时器属性
 * @handle:  [输出] 定时器句柄
 * @return 0 成功, -1 失败
 */
int rt_timer_create(const rt_timer_attr_t *attr,
                    rt_timer_handle_t **handle);

/**
 * rt_timer_start - 启动定时器
 * @handle: 定时器句柄
 * @return 0 成功, -1 失败
 */
int rt_timer_start(rt_timer_handle_t *handle);

/**
 * rt_timer_stop - 停止定时器
 * @handle: 定时器句柄
 * @return 0 成功, -1 失败
 */
int rt_timer_stop(rt_timer_handle_t *handle);

/**
 * rt_timer_pause - 暂停定时器
 * @handle: 定时器句柄
 * @return 0 成功, -1 失败
 */
int rt_timer_pause(rt_timer_handle_t *handle);

/**
 * rt_timer_resume - 恢复定时器
 * @handle: 定时器句柄
 * @return 0 成功, -1 失败
 */
int rt_timer_resume(rt_timer_handle_t *handle);

/**
 * rt_timer_set - 修改定时器参数 (需先停止)
 * @handle:     定时器句柄
 * @interval_ns: 新间隔
 * @mode:        新模式
 * @return 0 成功, -1 失败
 */
int rt_timer_set(rt_timer_handle_t *handle,
                 uint64_t interval_ns,
                 enum rt_timer_mode mode);

/**
 * rt_timer_destroy - 销毁定时器
 * @handle: 定时器句柄 (销毁后置为 NULL)
 * @return 0 成功, -1 失败
 */
int rt_timer_destroy(rt_timer_handle_t **handle);

/* --- Timer Manager (自动调度) --- */

/**
 * rt_timer_manager_run - 启动 Timer Manager 事件循环
 * 阻塞读取内核事件并分发到注册的回调
 * 需在 rt_timer_init 后、创建定时器后调用
 * @return 仅在出错时返回
 */
int rt_timer_manager_run(void);

/**
 * rt_timer_manager_stop - 停止 Timer Manager 事件循环
 */
void rt_timer_manager_stop(void);

/* --- 工具函数 --- */

/**
 * rt_timer_status - 查询定时器状态
 * @handle: 定时器句柄
 * @status: [输出] 状态结构
 * @return 0 成功, -1 失败
 */
int rt_timer_get_status(rt_timer_handle_t *handle,
                        struct rt_timer_status *status);

/**
 * rt_timer_max_count - 获取内核支持的最大定时器数
 */
int rt_timer_get_max_count(void);

/**
 * rt_timer_nanos_to_sec - 纳秒转秒 (double)
 */
double rt_timer_nanos_to_sec(uint64_t ns);

/**
 * rt_timer_sec_to_nanos - 秒转纳秒
 */
uint64_t rt_timer_sec_to_nanos(double sec);

#ifdef __cplusplus
}
#endif

#endif /* _RT_TIMER_H_ */