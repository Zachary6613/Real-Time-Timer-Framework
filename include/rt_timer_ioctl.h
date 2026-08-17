/*
 * rt_timer_ioctl.h - 公共 IOCTL 协议头文件
 *
 * 定义内核模块与用户态库之间的 IOCTL 命令、数据结构
 * 这是内核态与用户态共享的唯一接口协议
 */

#ifndef _RT_TIMER_IOCTL_H_
#define _RT_TIMER_IOCTL_H_

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

/* 设备名称 */
#define RT_TIMER_DEV_NAME      "rt_timer"
#define RT_TIMER_DEV_PATH      "/dev/rt_timer"

/* IOCTL 魔数 */
#define RT_TIMER_IOC_MAGIC     'T'

/* 定时器模式 */
enum rt_timer_mode {
    RT_TIMER_MODE_ONESHOT  = 0,   /* 单次触发 */
    RT_TIMER_MODE_PERIODIC = 1,   /* 周期触发 */
};

/* 定时器状态 */
enum rt_timer_state {
    RT_TIMER_STATE_STOPPED  = 0,
    RT_TIMER_STATE_RUNNING  = 1,
    RT_TIMER_STATE_PAUSED   = 2,
    RT_TIMER_STATE_RELEASED = 3,
};

/* 时钟类型 */
enum rt_clock_type {
    RT_CLOCK_MONOTONIC = 0,       /* CLOCK_MONOTONIC */
    RT_CLOCK_REALTIME  = 1,       /* CLOCK_REALTIME  */
    RT_CLOCK_BOOTTIME  = 2,       /* CLOCK_BOOTTIME  */
};

/**
 * struct rt_timer_create_params - 定时器创建参数
 * @mode:       定时器模式 (oneshot/periodic)
 * @clock_type: 时钟类型
 * @interval_ns: 周期/超时时间 (纳秒)
 * @timer_id:    [返回] 内核分配的定时器 ID
 */
struct rt_timer_create_params {
    uint32_t mode;
    uint32_t clock_type;
    uint64_t interval_ns;
    uint32_t timer_id;       /* out */
    uint32_t _reserved;
};

/**
 * struct rt_timer_set_params - 定时器设置参数
 * @timer_id:    定时器 ID
 * @interval_ns: 新的间隔时间 (纳秒)
 * @mode:        新的模式
 */
struct rt_timer_set_params {
    uint32_t timer_id;
    uint32_t mode;
    uint64_t interval_ns;
};

/**
 * struct rt_timer_status - 定时器状态查询
 * @timer_id:  定时器 ID
 * @state:     当前状态
 * @mode:      当前模式
 * @interval_ns: 当前间隔
 * @expires_ns:  下次到期时间 (ktime 纳秒)
 * @miss_count:  丢失的触发次数
 */
struct rt_timer_status {
    uint32_t timer_id;
    uint32_t state;
    uint32_t mode;
    uint64_t interval_ns;
    uint64_t expires_ns;
    uint64_t miss_count;
};

/**
 * struct rt_timer_event - 从内核读取的事件数据
 * 当用户态通过 read() 获取事件时，返回此结构
 */
struct rt_timer_event {
    uint32_t timer_id;
    uint64_t trigger_time_ns;   /* 触发时刻的硬件时间戳 */
    uint64_t sequence;          /* 该定时器的触发序列号 */
};

/* --- IOCTL 命令定义 --- */

/* 创建定时器 */
#define RT_TIMER_IOC_CREATE      _IOWR(RT_TIMER_IOC_MAGIC, 1, \
                                       struct rt_timer_create_params)

/* 启动定时器 */
#define RT_TIMER_IOC_START       _IOW(RT_TIMER_IOC_MAGIC, 2, uint32_t)

/* 停止定时器 */
#define RT_TIMER_IOC_STOP        _IOW(RT_TIMER_IOC_MAGIC, 3, uint32_t)

/* 暂停定时器 */
#define RT_TIMER_IOC_PAUSE       _IOW(RT_TIMER_IOC_MAGIC, 4, uint32_t)

/* 恢复定时器 */
#define RT_TIMER_IOC_RESUME      _IOW(RT_TIMER_IOC_MAGIC, 5, uint32_t)

/* 设置定时器参数 */
#define RT_TIMER_IOC_SET         _IOW(RT_TIMER_IOC_MAGIC, 6, \
                                      struct rt_timer_set_params)

/* 查询定时器状态 */
#define RT_TIMER_IOC_STATUS      _IOWR(RT_TIMER_IOC_MAGIC, 7, \
                                       struct rt_timer_status)

/* 销毁定时器 */
#define RT_TIMER_IOC_DESTROY     _IOW(RT_TIMER_IOC_MAGIC, 8, uint32_t)

/* 获取最大支持的定时器数量 */
#define RT_TIMER_IOC_MAX_COUNT   _IOR(RT_TIMER_IOC_MAGIC, 9, uint32_t)

/* 使能/禁用异步通知 (SIGIO) */
#define RT_TIMER_IOC_ASYNC       _IO(RT_TIMER_IOC_MAGIC, 10)

#endif /* _RT_TIMER_IOCTL_H_ */