/*
 * test_jitter.c - 定时器抖动测试
 *
 * 测量 100us 周期定时器的触发抖动 (jitter)：
 *   抖动 = 实际触发间隔 - 期望间隔 (100us)
 *
 * 使用条件变量等待采样完成，避免主线程轮询引入干扰。
 *
 * Usage: ./test_jitter [multi|merged] [samples=10000] [cpu]
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <pthread.h>

#include "../include/rt_timer.h"

#define MAX_SAMPLES 200000

/* 样本数据 */
static double  g_samples[MAX_SAMPLES];
static int     g_sample_count = 0;
static int     g_target_count = 10000;
static uint64_t g_last_time_ns = 0;
static int     g_warmed_up = 0;

/* 同步：回调采集完通知主线程 */
static pthread_mutex_t g_done_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_done_cond = PTHREAD_COND_INITIALIZER;

/* 百分比排序用 */
static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static void jitter_cb(uint32_t timer_id, uint64_t trigger_time_ns,
                      uint64_t sequence, void *user_data)
{
    (void)timer_id;
    (void)sequence;
    (void)user_data;

    if (!g_warmed_up) {
        g_last_time_ns = trigger_time_ns;
        g_warmed_up = 1;
        return;
    }

    if (g_sample_count >= g_target_count)
        return;

    uint64_t delta_ns = trigger_time_ns - g_last_time_ns;
    g_last_time_ns = trigger_time_ns;

    double jitter_us = (double)((int64_t)delta_ns - 100000) / 1000.0;
    g_samples[g_sample_count++] = jitter_us;

    if (g_sample_count >= g_target_count) {
        pthread_mutex_lock(&g_done_mtx);
        pthread_cond_signal(&g_done_cond);
        pthread_mutex_unlock(&g_done_mtx);
    }
}

static void print_stats(const char *label)
{
    if (g_sample_count == 0) {
        printf("  %s: no samples\n", label);
        return;
    }

    int n = g_sample_count;

    /* 排序用于百分位 */
    qsort(g_samples, n, sizeof(double), cmp_double);

    double sum = 0, sum_sq = 0;
    double min_val = g_samples[0];
    double max_val = g_samples[n - 1];

    for (int i = 0; i < n; i++) {
        double v = g_samples[i];
        sum += v;
        sum_sq += v * v;
    }

    double mean = sum / n;
    double variance = (sum_sq / n) - (mean * mean);
    double stddev = sqrt(variance < 0 ? 0 : variance);

    /* 百分位 */
    double p50, p90, p99, p999;
    {
        int idx50  = (int)(50.0 * n / 100.0);
        int idx90  = (int)(90.0 * n / 100.0);
        int idx99  = (int)(99.0 * n / 100.0);
        int idx999 = (int)(99.9 * n / 100.0);
        if (idx50 >= n)  idx50 = n - 1;
        if (idx90 >= n)  idx90 = n - 1;
        if (idx99 >= n)  idx99 = n - 1;
        if (idx999 >= n) idx999 = n - 1;
        p50  = g_samples[idx50];
        p90  = g_samples[idx90];
        p99  = g_samples[idx99];
        p999 = g_samples[idx999];
    }

    double abs_mean = 0;
    for (int i = 0; i < n; i++)
        abs_mean += fabs(g_samples[i]);
    abs_mean /= n;

    printf("\n--- %s Jitter Stats (samples=%d) ---\n", label, n);
    printf("  Expected interval :     100 us\n");
    printf("  Min jitter       : %9.3f us\n", min_val);
    printf("  Max jitter       : %9.3f us\n", max_val);
    printf("  Range (peak-peak): %9.3f us\n", max_val - min_val);
    printf("  Mean jitter      : %9.3f us\n", mean);
    printf("  Mean |jitter|    : %9.3f us\n", abs_mean);
    printf("  Std deviation    : %9.3f us\n", stddev);
    printf("  |mean| + 3*stddev: %9.3f us\n", fabs(mean) + 3 * stddev);
    printf("  P50  (median)    : %9.3f us\n", p50);
    printf("  P90              : %9.3f us\n", p90);
    printf("  P99              : %9.3f us\n", p99);
    printf("  P99.9            : %9.3f us\n", p999);
}

static void print_raw_head(int n)
{
    printf("\n--- Raw Data (first %d samples, us) ---\n", n);
    for (int i = 0; i < n && i < g_sample_count; i++)
        printf("  %4d: %+8.3f us\n", i + 1, g_samples[i]);
    if (g_sample_count > n)
        printf("  ... (%d more samples)\n", g_sample_count - n);
}

int main(int argc, char *argv[])
{
    rt_timer_handle_t *h = NULL;
    rt_timer_attr_t attr;
    enum rt_timer_sched_mode mode = RT_TIMER_SCHED_MULTI;
    const char *mode_name = "multi";

    if (argc > 1) {
        if (strcmp(argv[1], "merged") == 0) {
            mode = RT_TIMER_SCHED_MERGED;
            mode_name = "merged";
        }
    }

    if (argc > 2) {
        g_target_count = atoi(argv[2]);
        if (g_target_count <= 0 || g_target_count > MAX_SAMPLES)
            g_target_count = 10000;
    }

    int cpu = -1;
    if (argc > 3)
        cpu = atoi(argv[3]);

    printf("========================================\n");
    printf("  100us Timer Jitter Test\n");
    printf("  Mode    : %s\n", mode_name);
    printf("  Samples : %d\n", g_target_count);
    if (cpu >= 0)
        printf("  CPU     : %d (affinity)\n", cpu);
    else
        printf("  CPU     : default (no affinity)\n");
    printf("========================================\n");

    rt_timer_init_attr_t init_attr = {
        .sched_mode   = mode,
        .clock_type   = RT_CLOCK_MONOTONIC,
        .cpu_affinity = cpu,
    };

    if (rt_timer_init(&init_attr) < 0) {
        printf("rt_timer_init failed: %s\n", strerror(errno));
        return 1;
    }

    memset(&attr, 0, sizeof(attr));
    attr.mode        = RT_TIMER_MODE_PERIODIC;
    attr.clock_type  = RT_CLOCK_MONOTONIC;
    attr.interval_ns = 100000;   /* 100 us = 10kHz */
    attr.callback    = jitter_cb;

    if (rt_timer_create(&attr, &h) < 0) {
        printf("rt_timer_create failed: %s\n", strerror(errno));
        rt_timer_fini();
        return 1;
    }

    if (rt_timer_manager_run() < 0) {
        printf("rt_timer_manager_run failed: %s\n", strerror(errno));
        rt_timer_destroy(&h);
        rt_timer_fini();
        return 1;
    }

    printf("\nStarting 100us timer (10 kHz)...\n");
    if (rt_timer_start(h) < 0) {
        printf("rt_timer_start failed: %s\n", strerror(errno));
        rt_timer_destroy(&h);
        rt_timer_fini();
        return 1;
    }

    /* 用条件变量等待，不上 CPU 轮询 */
    printf("Collecting %d samples (waiting)...\n", g_target_count);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&g_done_mtx);
    while (g_sample_count < g_target_count) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += 30;
        pthread_cond_timedwait(&g_done_cond, &g_done_mtx, &ts);
    }
    pthread_mutex_unlock(&g_done_mtx);

    clock_gettime(CLOCK_MONOTONIC, &end);
    double elapsed = (end.tv_sec - start.tv_sec)
                   + (end.tv_nsec - start.tv_nsec) / 1e9;

    rt_timer_stop(h);
    rt_timer_destroy(&h);
    rt_timer_fini();

    print_stats(mode_name);
    printf("\n  Elapsed          : %6.3f s\n", elapsed);
    printf("  Avg interval     : %6.3f us\n", elapsed / g_sample_count * 1e6);

    print_raw_head(20);

    return 0;
}