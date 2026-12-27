// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 上游 main（2026-10-31 合并）新增、由共享运行时调用的平台钩子的鸿蒙实现。
// 地址布局与安卓同一过渡预算（快照里鸿蒙一直用这套旧布局）；客体 Vulkan 直通（安卓 direct_vk.c /
// direct_session.c，"vk-direct"）鸿蒙未接：按"本局从未配置"作答，不伪造排空或会话。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "../../runtime/src/native.h"
#include "../../android/native/runtime/platform/layout_android.inc"
#include "../../android/native/redlog.h"

int plat_layout_override(const char *npdm, uint32_t as_type, uint64_t sysres,
                         uint64_t program_id, uint64_t window_base, uint64_t window_size,
                         struct s2a_layout *out, uint64_t *need, char *detail, size_t detail_size) {
    if (!npdm || !out || !need || !detail || !detail_size) return EINVAL;
    char path[1100]; snprintf(path, sizeof path, "%s", npdm);
    char *slash = strrchr(path, '/');
    snprintf(slash ? slash + 1 : path, sizeof path - (size_t)(slash ? slash + 1 - path : 0), "addr_need.tsv");
    s2a_layout_requirements req; const char *why = NULL;
    if (s2a_android_layout_requirements_read(path, program_id, &req, &why) < 0) {
        snprintf(detail, detail_size, "%s", why ? why : "读取地址需求失败"); return EINVAL;
    }
    if (s2a_android_layout_split(&req, 0, &why, detail, detail_size) < 0) {   // 失败时 detail 里是具体数字，接在原因后面
        char nums[256]; snprintf(nums, sizeof nums, "%s", detail);
        snprintf(detail, detail_size, "%s%s%s", why ? why : "地址预算无效", nums[0] ? "：" : "", nums); return EINVAL;
    }
    *need = s2a_android_layout_need(as_type, sysres, &req);
    int rc = s2a_android_layout_compute(as_type, sysres, &req, window_base, window_size, out);
    if (rc) { snprintf(detail, detail_size, "OHOS 地址布局失败：%d（窗口 %llu MiB，要 %llu MiB）", rc, (unsigned long long)(window_size >> 20), (unsigned long long)(*need >> 20)); return EINVAL; }
    return 0;
}

struct s2a_wsi_api;
int s2a_android_vk_session_prepare(const struct s2a_wsi_api *api, const char *game_dir, const char *state_dir) {
    (void)api; (void)game_dir; (void)state_dir; return 0;
}
int s2a_android_vk_skip_module(const char *name) { (void)name; return 0; }
int s2a_android_vk_quiesce(void) { return -1; }
int s2a_android_vk_drain_admitted(void) { return 0; }

// v0.1.0 新增钩子：客体 Vulkan 直通鸿蒙未接，NVN 客体走 NVN 直连表，这里按"不是 vk-direct 的 NVN 客体"作答。
int s2a_android_vk_nvn_guest(void) { return 0; }
// GS+遮挡查询探测（安卓 posix_spawn 打包进 APK 的探测程序）鸿蒙没有这个可执行件：
// 返回非零 = 无结果，能力层读到"不支持"，方向安全；device lost 回写同样无处可写。
int s2a_capprobe_ensure(void) { return -1; }
void s2a_capprobe_runtime_lost(void) {}
// 安卓 QA 调试开关（关 swapchain_maintenance1 的 present fence）；鸿蒙 Maleoon 本来就没有这个扩展。
int s2a_android_qa_no_present_fence(void) { return 0; }
// 安卓按 CPU 容量给游戏线程分大小核（capacity_affinity.cpp，C++ 运行时）；鸿蒙用 OHOS SDK 的 QoS 档位
// （<qos/qos.h>，libqos 由 link_engine.py -lqos 链入）：68cc00dad 双档调度的鸿蒙侧最小接法——
//   角色 0（游戏热点线程，thread.c 起游戏线程即进）QOS_USER_INTERACTIVE、角色 1（录制线程）QOS_USER_INITIATED，
//   离开恢复 QOS_DEFAULT（同安卓「离开角色把掩码放回宽口径」的可逆语义）。QoS 只改档不改亲和性；引擎不带
//   C++ 运行时，这里保持纯 C。头文件随 SDK sysroot 提供（performance_ohos.cpp 同款用法）。
#include <qos/qos.h>
#include <sys/syscall.h>
#include <unistd.h>
extern void s2a_ohos_report_guest_main(int tid) __attribute__((weak));
void s2a_capacity_enter(int role) {
    static int logged;
    QoS_Level level = role == 1 ? QOS_USER_INITIATED : QOS_USER_INTERACTIVE;
    int rc = OH_QoS_SetThreadQoS(level);
    if (!logged++) fprintf(stderr, "[OHOS qos] capacity role=%d level=%d rc=%d\n", role, (int)level, rc);
    if (role == 0 && s2a_ohos_report_guest_main) s2a_ohos_report_guest_main((int)syscall(SYS_gettid));
}
void s2a_capacity_pin_guest_cluster(void) {
    static int logged;
    int rc = OH_QoS_SetThreadQoS(QOS_USER_INTERACTIVE);
    if (!logged++) fprintf(stderr, "[OHOS qos] pin_guest_cluster level=%d rc=%d\n", (int)QOS_USER_INTERACTIVE, rc);
}
void s2a_capacity_pin_little(void) {
    static int logged;
    int rc = OH_QoS_SetThreadQoS(QOS_DEFAULT);
    if (!logged++) fprintf(stderr, "[OHOS qos] pin_little level=%d rc=%d\n", (int)QOS_DEFAULT, rc);
}
void s2a_capacity_leave(int role) {
    (void)role;
    OH_QoS_SetThreadQoS(QOS_DEFAULT);
}
void s2a_capacity_check(void) {}
void s2a_capacity_foreground(int foreground) { (void)foreground; }
void s2a_capacity_stop(void) {}

// 安卓线程分级降 nice（plat_android.c s2a_android_set_thread_nice）的鸿蒙实现：录制（nvn_vk_dq.inc -2）/
//   提交（rp_exec.c -4）/ 上屏（rp_present.c）/ 游戏子线程（thread.c +2/+4）等弱引用点在鸿蒙直接生效。
//   安卓按 nice 值 setpriority；鸿蒙 libqos 只认档位——nice<0（提级）进 QOS_USER_INTERACTIVE，
//   0 与正数（降档 / 复位）回 QOS_DEFAULT。返回值口径同安卓：0 = 成功，非 0 = errno。
int s2a_android_set_thread_nice(int nice_value) {
    (void)nice_value;
    return OH_QoS_SetThreadQoS(nice_value < 0 ? QOS_USER_INTERACTIVE : QOS_DEFAULT);
}

// ---- O-2（同步上游 v0.2.6）：上游安卓新接线，鸿蒙暂不接，给空实现保持合并前行为 ----
// S2A_DOCS 文档根绑定（docs_android.c）：合并前鸿蒙不设 S2A_DOCS，这里继续不设。
int s2a_android_docs_bind(const char *state_dir) {
    // 崩溃取证链（crash_android_fatal.inc 的 red.log 落盘）的目录注入：安卓由 Java 侧 bridge 起局时给，
    //   鸿蒙没有 Java 侧，起局必经的 docs 绑定（android/native/runtime/runtime.c
    //   s2a_android_docs_bind(r->services.state_dir)）同一刻把 state 目录交给 redlog.c（同目录、按款私有可写）。
    //   注入失败只少崩溃取证文件，不拦起局，返回值维持原语义（0）。
    if (state_dir && state_dir[0] == '/') s2a_android_redlog_set_dir(state_dir);
    return 0;
}
// 停帧救场「这款下次也关」标记（docs_android.c，main 9df13c4c2）：鸿蒙不设 S2A_DOCS、没有游戏库面板，不读标记。
int s2a_android_stall_off_apply(const char *docs) { (void)docs; return 0; }
// 直连安全网武装（dguard_android.c + runtime/src/dguard.c）：鸿蒙不武装，恒放行。
int s2a_android_dguard_launch(uint64_t program_id, const char *game_data_dir, unsigned direct_abi) {
    (void)program_id; (void)game_data_dir; (void)direct_abi; return 0;
}
// 其他模拟器 / 工具存档导入的待读目录（#3268，docs_android.c）：state 目录的同级 SaveData。纯 POSIX
//   路径推导（与安卓 docs_android.c 同一口径），鸿蒙原样接：消费方 SaveFolder.ReadPendingImport 对
//   目录缺失 / 为空安全跳过，没有导入存档时行为同未设环境变量。
int s2a_android_save_import_bind(const char *state_dir) {
    if (!state_dir || state_dir[0] != '/') return EINVAL;
    size_t end = strlen(state_dir);
    while (end > 1 && state_dir[end - 1] == '/') end--;
    size_t slash = end;
    while (slash > 0 && state_dir[slash - 1] != '/') slash--;
    if (slash <= 1) return EINVAL;   // 没有父目录（或直接挂在根下）：没处可并肩
    size_t parent = slash - 1;
    if (parent > 4000) return ENAMETOOLONG;
    char folder[4096];
    int n = snprintf(folder, sizeof folder, "%.*s/SaveData", (int)parent, state_dir);
    if (n < 0 || (size_t)n >= sizeof folder) return ENAMETOOLONG;
    return setenv("S2A_SAVE_IMPORT_FOLDER", folder, 1) ? errno : 0;
}
