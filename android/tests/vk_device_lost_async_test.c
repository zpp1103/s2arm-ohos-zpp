// SPDX-License-Identifier: Apache-2.0
// 异步提交的丢设备日志。驱动桩在真实提交入口记录收到的段，核对首报和逐段候选。
#ifdef __APPLE__
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t pthread_spinlock_t;
extern int pthread_spin_init(pthread_spinlock_t *, int);
extern int pthread_spin_lock(pthread_spinlock_t *);
extern int pthread_spin_unlock(pthread_spinlock_t *);
extern int pthread_condattr_setclock(pthread_condattr_t *, clockid_t);
extern int pthread_getcpuclockid(pthread_t, clockid_t *);
#endif
#include "backend_vulkan.c"
#undef vkQueueSubmit

static struct vk_segment seg[5];
static struct nvn_gpu_cmd_s cmd[5];
static struct s2a_vk_device dev;
static struct nvn_gpu_pipe_s pipe_cs;
static struct nvn_gpu_shader_s shader;
static unsigned calls, failures, reports, rows, segments;
enum { SUBMIT_LOSS, FENCE_LOSS, ENQUEUE_DURING_CALL, EMPTY_SUBMIT };
static int scenario;
static unsigned query_calls, query_logs, work_logs;
#undef vkGetQueryPoolResults
VKAPI_ATTR VkResult VKAPI_CALL vkGetQueryPoolResults(VkDevice d, VkQueryPool q, uint32_t first, uint32_t count,
                                                     size_t bytes, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    query_calls++;
    if (first || count != 2 || stride != 16 || bytes != 32 ||
        flags != (VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)) {
        failures++;
        return VK_ERROR_UNKNOWN;
    }
    uint64_t values[4] = {11, 1, 0, 0};
    memcpy(data, values, sizeof values);
    return VK_NOT_READY;
}

int nvn_plat_flag(const char *name, int fallback) { return fallback; }
void nvn_plat_log(int level, const char *cls, const char *line) {
    if (strstr(line, "qr=1 可用=1/0")) {
        if (strstr(line, "signal=4294967303 wsi_seq=0")) query_logs++;
    }
    if (strstr(line, "device-lost work ")) {
        if (scenario != EMPTY_SUBMIT || !strstr(line, "role=submit-uncertain signal=3 tracked=1 recs=5 ops=0000004000000006 ") ||
            !strstr(line, "refs=7 newimg=2 reports=1")) {
            fprintf(stderr, "FAIL: wrong segment work %s\n", line);
            failures++;
        }
        work_logs++;
    }
    if (strstr(line, "device-lost first ")) {
        const char *scope = (scenario == SUBMIT_LOSS || scenario == EMPTY_SUBMIT) ? "accepted_unretired=0 submit_uncertain=1 " : "accepted_unretired=2 submit_uncertain=1 ";
        reports++;
        if (!strstr(line, scope)) { fprintf(stderr, "FAIL: expected %s got %s\n", scope, line); failures++; }
    } else if (strstr(line, "device-lost segment ")) {
        static const char *const expected[] = {
            "role=observed signal=1 ", "role=inflight signal=2 ", "role=submit-uncertain signal=3 ",
            "role=retired signal=42 "
        };
        unsigned i = 0;
        while (i < 4 && !strstr(line, expected[i])) i++;
        const char *detail = i == 2 && scenario == EMPTY_SUBMIT ? "cmd=1 rows=0 truncated=0" :
                             i == 3 ? "cmd=1 rows=1 truncated=1" : "cmd=1 rows=1 truncated=0";
        if (i == 4 || (segments & (1u << i)) || !strstr(line, detail)) {
            fprintf(stderr, "FAIL: unexpected or duplicate segment %s\n", line);
            failures++;
        }
        segments |= 1u << i;
    } else if (strstr(line, "device-lost candidate ")) {
        if (scenario == EMPTY_SUBMIT && strstr(line, "role=retired signal=42 ")) return;
        static const char *const expected[] = {
            "role=observed signal=1 ", "role=inflight signal=2 ", "role=submit-uncertain signal=3 "
        };
        unsigned i = 0;
        while (i < 3 && !strstr(line, expected[i])) i++;
        if (i == 3 || (scenario == SUBMIT_LOSS && i != 2) || (rows & (1u << i))) {
            fprintf(stderr, "FAIL: unexpected or duplicate candidate %s\n", line);
            failures++;
        }
        rows |= 1u << i;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    calls++;
    if (f != seg[3].fence) return VK_SUCCESS;
    // 录制线程可能比 commit 入队快。真实入队会清除 submitting，驱动此时还没有返回。
    if (scenario == ENQUEUE_DURING_CALL) enqueue_segment(&g, &seg[3]);
    if (scenario != SUBMIT_LOSS) device_loss_report(&g, &seg[1], LOSS_OBSERVED);
    return VK_ERROR_DEVICE_LOST;
}

// 稀疏堆的提交入口也引用绑定调用；本测试不建稀疏堆，走到这里就是提交路径接错了。
#undef vkQueueBindSparse
VKAPI_ATTR VkResult VKAPI_CALL vkQueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f) {
    fprintf(stderr, "FAIL: unexpected vkQueueBindSparse without a sparse heap\n");
    failures++;
    return VK_ERROR_DEVICE_LOST;
}

int main(void) {
    g.dev = &dev;
    pipe_cs.cshader = &shader;
    for (unsigned i = 1; i <= 4; i++) {
        seg[i].signal = i;
        seg[i].fence = (VkFence)(uintptr_t)i;
        seg[i].cmd = &cmd[i];
        seg[i].submitted = 1;
        loss_note_program(&cmd[i], &pipe_cs);
    }
    for (scenario = SUBMIT_LOSS; scenario <= ENQUEUE_DURING_CALL; scenario++) {
        const int fence_loss = scenario != SUBMIT_LOSS;
        g.loss_reported = 0;
        g_asub_fail = 0;
        calls = reports = rows = segments = 0;
        g.active_segment = &seg[fence_loss ? 1 : 3];
        g.qhead = &seg[fence_loss ? 2 : 4];
        g.qtail = scenario == ENQUEUE_DURING_CALL ? &seg[2] : &seg[4];
        seg[2].next = scenario == ENQUEUE_DURING_CALL ? NULL : &seg[3];
        seg[3].next = scenario == ENQUEUE_DURING_CALL ? NULL : &seg[4];
        for (int i = 1; i <= 4; i++) atomic_store(&seg[i].asub, ASUB_PENDING);
        if (fence_loss) {
            asub_exec(&seg[1], NULL);
            asub_exec(&seg[2], NULL);
        }
        asub_exec(&seg[3], NULL);
        asub_exec(&seg[4], NULL);  // 前驱失败，录制线程没有向驱动提交第 4 段
        device_loss_report(&g, &seg[3], LOSS_SUBMIT_UNCERTAIN);
        if (calls != (fence_loss ? 3u : 1u) || reports != 1 || segments != rows || rows != (fence_loss ? 7u : 4u)) {
            fprintf(stderr, "FAIL: scenario=%d driver calls=%u reports=%u mask=%#x segments=%#x\n",
                    scenario, calls, reports, rows, segments);
            failures++;
        }
    }
    // 读档失败时初报 signal 可没有程序行，前一段则已退役且有截断。
    g.loss_reported = g_asub_fail = 0;
    g.active_segment = g.qhead = g.qtail = NULL;
    atomic_store(&g.submitting, NULL);
    reports = segments = rows = 0;
    scenario = EMPTY_SUBMIT;
    seg[1].signal = 42;
    cmd[1].loss_programs_truncated = 1;
    loss_retire_locked(&g, &seg[1]);
    cmd[3].loss_nprograms = 0;
    // 同一句柄上轮有填充。本轮只有屏障、复制、时间戳，不能带入旧操作。
    g_nvn_diag = NVN_DIAG_GPUTIME;
    VkCommandBuffer cb = cmd[3].cb = (VkCommandBuffer)(uintptr_t)73;
    pd_register_val(cb, 0);
    DQ_PD(OP_vkCmdFillBuffer);
    pd_unregister(cb);
    pd_register_val(cb, 0);
    DQ_PD(OP_DQ_BEGIN_CMD);
    DQ_PD(OP_vkCmdPipelineBarrier);
    DQ_PD(OP_vkCmdCopyBuffer);
    DQ_PD(OP_vkCmdWriteTimestamp);
    DQ_PD(OP_DQ_END_CMD);
    cmd[3].nrefs = 7;
    cmd[3].n_newimg = 2;
    cmd[3].report_count = 1;
    device_loss_report(&g, &seg[3], LOSS_SUBMIT_UNCERTAIN);
    pd_unregister(cb);
    g_nvn_diag = 0;
    if (work_logs != 1) { fprintf(stderr, "FAIL: empty segment work logs=%u\n", work_logs); failures++; }
    if (reports != 1 || segments != 12 || rows) {
        fprintf(stderr, "FAIL: empty trigger reports=%u segments=%#x rows=%#x\n", reports, segments, rows);
        failures++;
    }
    // 和程序行分开限制段数。无命令对象、行容量耗尽、段容量耗尽分别计数。
    struct loss_snapshot snap = {0};
    struct vk_segment empty = {.signal = 99};
    loss_capture(&snap, &empty, LOSS_INFLIGHT);
    if (snap.nsegments != 1 || snap.segments[0].cmd || snap.segments[0].rows ||
        snap.segments[0].signal != 99 || snap.segments[0].truncated) {
        fprintf(stderr, "FAIL: segment without command was lost or misclassified\n");
        failures++;
    }
    snap.nitems = LOSS_SNAPSHOT_STAGES;
    loss_capture(&snap, &seg[2], LOSS_OBSERVED);
    if (snap.nsegments != 2 || !snap.segments[1].cmd || !snap.segments[1].truncated ||
        snap.segments[1].rows || !snap.truncated_log) {
        fprintf(stderr, "FAIL: row capacity must mark the affected segment\n");
        failures++;
    }
    for (int i = 0; i < LOSS_SEGMENT_LIMIT; i++) loss_capture(&snap, &empty, LOSS_INFLIGHT);
    if (snap.nsegments != LOSS_SEGMENT_LIMIT || snap.omitted != 2 || snap.accepted != LOSS_SEGMENT_LIMIT + 2) {
        fprintf(stderr, "FAIL: segment omission must preserve accepted count\n");
        failures++;
    }
    // 栅栏成功后查询末尾时间戳仍不可用。诊断须注明原段，不能改取数方式或补等。
    struct nvn_gpu_cmd_s stamp = {.gtq = (VkQueryPool)(uintptr_t)1, .gt_commit_ns = now_ns()};
    struct vk_segment timed = {.cmd = &stamp, .signal = UINT64_C(4294967303)};
    g.gt_bits = 64;
    g.gt_period = 1.0;
    uint64_t adpf_ns = 0;
    if (gpu_time_take(&timed, 0, &adpf_ns) || stamp.gt_ok || query_calls != 1 || query_logs != 1) {
        fprintf(stderr, "FAIL: unavailable query calls=%u attributed=%u\n", query_calls, query_logs);
        failures++;
    }
    free(g.submitted);
    printf("async device-lost candidates: scenarios=4 failures=%u\n", failures);
    return failures != 0;
}
