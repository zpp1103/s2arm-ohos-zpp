// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 预热让路：前台压力窗口的纯 C 原子时间戳判定（宿主单测可直接包含，无平台依赖）。
//   前台等待栅栏超时 / 提交偏慢时由 backend_vulkan.c 置位；窗口 100 ms，过期自动衰减。
//   缺省值：__OHOS__ 平台 20 ms（Maleoon 935 无 GPL，冷启期 3 路预热与前台读档争抢会 device-lost），
//   其它平台 0 = 关。调用方以 nvn_plat_flag("nvk_warm_backoff_ms", NVK_WARM_BACKOFF_DEFAULT_MS) 取值，
//   显式设 0 仍可关闭；只有 > 0 时才看这个窗口。
#pragma once

#include <stdatomic.h>
#include <stdint.h>

#define NVK_WARM_PRESSURE_WINDOW_NS (100ull * 1000ull * 1000ull)
#define NVK_WARM_BACKOFF_MAX_MS 200
#ifdef __OHOS__
#define NVK_WARM_BACKOFF_DEFAULT_MS 20
#define NVK_CANON_WARM_WORKERS_DEFAULT 2
#else
#define NVK_WARM_BACKOFF_DEFAULT_MS 0
#define NVK_CANON_WARM_WORKERS_DEFAULT 0
#endif

// 规范配方预热并发路数解析：flag_val <= 0 表示沿用大核上限 cap_w（非 OHOS 缺省零行为变化）；
// flag_val > 0 时夹紧至 [1, cap_w]（OHOS 缺省 2 路，压低 Maleoon 935 驱动编译内存峰值与抢占）。
static inline int nvk_canon_warm_workers_resolve(int cap_w, int flag_val) {
    if (cap_w < 1) cap_w = 1;
    if (flag_val <= 0) return cap_w;
    return flag_val > cap_w ? cap_w : flag_val;
}

// now_ns：单调钟纳秒读数（调用方同一时刻的时间基准；时间戳 0 表示从未置位）。
static inline void nvk_warm_pressure_mark_ns(_Atomic uint64_t *stamp, uint64_t now_ns) {
    if (!stamp) return;
    uint64_t old = atomic_load_explicit(stamp, memory_order_relaxed);
    while (old < now_ns &&
           !atomic_compare_exchange_weak_explicit(stamp, &old, now_ns, memory_order_release, memory_order_relaxed)) {}
}

static inline int nvk_warm_pressure_active_ns(const _Atomic uint64_t *stamp, uint64_t now_ns) {
    if (!stamp) return 0;
    const uint64_t at = atomic_load_explicit((_Atomic uint64_t *)stamp, memory_order_acquire);
    return at != 0 && now_ns >= at && (now_ns - at) < NVK_WARM_PRESSURE_WINDOW_NS;
}

// 退让毫秒数夹紧：0 = 关（直接旁路）；负值同 0；上限 200。
static inline int nvk_warm_backoff_clamp_ms(int backoff_ms) {
    if (backoff_ms <= 0) return 0;
    return backoff_ms > NVK_WARM_BACKOFF_MAX_MS ? NVK_WARM_BACKOFF_MAX_MS : backoff_ms;
}

// 本拍要不要让路：开关开（>0）且（前台压力窗口有效 或 首遇排队有需求）。
static inline int nvk_warm_backoff_due(int backoff_ms, const _Atomic uint64_t *stamp, uint64_t now_ns,
                                       int demand_pending) {
    return nvk_warm_backoff_clamp_ms(backoff_ms) > 0 &&
           (demand_pending > 0 || nvk_warm_pressure_active_ns(stamp, now_ns));
}
