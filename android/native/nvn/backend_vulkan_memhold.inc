// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// ---------------------------------------------------------------- 显存占位（诊断，缺省关）
// 开关 nvk_mem_hold_mb（> 0 才开）：会话开启 nvk_mem_hold_delay_s 秒（缺省 60）后，每 nvk_mem_hold_step_s 秒（缺省 2）占一块
//   nvk_mem_hold_step_mb MiB（缺省 64）的主机可见显存，逐 4 KiB 页写 1 字节落物理页，占到合计 nvk_mem_hold_mb 为止，会话关闭才放。
//   每块走显存账（memacct big / step / tick 行照常带），不绑任何游戏资源、不参与淘汰。玩家包读不到开关，恒不开。
// 用途：反证「显存过线即崩」。崩局与健康局差的不只是显存总量，还有它在各堆上的分布和读档那一帧的负载；健康局凭空多占：
//   过线即崩 → 定案是显存；过线不崩 → 显存只是伴随现象，回到读档那一帧的负载上找。
//   nvk_mem_hold_heap 选堆：-1（缺省）= 引擎共享缓冲（frontend-buf / 上传暂存）缺省走的类型；>= 0 = 该显存堆里第一个主机可见类型——
//   两个堆各跑一局，分得出「进程总量封顶」还是「主机可见的小堆挤爆」。
struct memhold_blk { VkBuffer buf; VkDeviceMemory mem; void *map; uint64_t bytes; uint32_t type, heap; struct memhold_blk *next; };
static pthread_mutex_t g_memhold_mu = PTHREAD_MUTEX_INITIALIZER;
static struct memhold_blk *g_memhold_blks;
static uint64_t g_memhold_bytes; static uint32_t g_memhold_n;
static _Atomic int g_memhold_stop, g_memhold_on; static pthread_t g_memhold_tid;

static int memhold_mb(void) { return nvn_plat_flag("nvk_mem_hold_mb", 0); }
// 占位块的显存类型：缓冲不支持的类型跳过
static int memhold_type(uint32_t type_bits) {
    const int heap = nvn_plat_flag("nvk_mem_hold_heap", -1);
    const VkPhysicalDeviceMemoryProperties *mp = &g.dev->memory;
    if (heap < 0)
        return (int)s2a_vk_memory_type(g.dev, type_bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    for (uint32_t i = 0; i < mp->memoryTypeCount && i < 32; i++)
        if (mp->memoryTypes[i].heapIndex == (uint32_t)heap && (type_bits & (1u << i)) &&
            (mp->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            return (int)i;
    return -1;
}
static struct memhold_blk *memhold_alloc(uint64_t bytes, char *why, size_t why_n) {
    struct memhold_blk *b = calloc(1, sizeof *b);
    if (!b) { snprintf(why, why_n, "结构体分配失败"); return NULL; }
    VkBufferCreateInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = vkCreateBuffer(g.d, &bi, NULL, &b->buf);
    if (r != VK_SUCCESS) { snprintf(why, why_n, "vkCreateBuffer rc=%d", (int)r); goto fail; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g.d, b->buf, &req);
    const int type = memhold_type(req.memoryTypeBits);
    if (type < 0) { snprintf(why, why_n, "没有满足要求的显存类型（兼容位 %#x）", req.memoryTypeBits); goto fail; }
    VkMemoryAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = (uint32_t)type;
    r = ma_alloc(g.d, &ai, &b->mem, NVK_MA_OTHER);
    if (r != VK_SUCCESS || !b->mem) {
        snprintf(why, why_n, "vkAllocateMemory rc=%d（%.1f MiB，显存类型 %d）", (int)r, (double)req.size / 1048576.0, type);
        goto fail;
    }
    b->bytes = req.size;
    b->type = (uint32_t)type;
    b->heap = g.dev->memory.memoryTypes[type].heapIndex;
    r = vkBindBufferMemory(g.d, b->buf, b->mem, 0);
    if (r == VK_SUCCESS) r = vkMapMemory(g.d, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map);
    if (r != VK_SUCCESS || !b->map) {
        snprintf(why, why_n, "绑定 / 映射 rc=%d", (int)r);
        vkDestroyBuffer(g.d, b->buf, NULL);
        vkFreeMemory(g.d, b->mem, NULL);
        free(b);
        return NULL;
    }
    return b;
fail:
    if (b->buf) vkDestroyBuffer(g.d, b->buf, NULL);
    free(b);
    return NULL;
}
static void memhold_sleep(int seconds) {   // 200 ms 一片：关会话时不等整段
    for (int i = 0; i < seconds * 5 && !atomic_load_explicit(&g_memhold_stop, memory_order_relaxed); i++) {
        struct timespec ts = {0, 200000000};
        nanosleep(&ts, NULL);
    }
}
static void *memhold_main(void *arg) {
    (void)arg;
    const uint64_t total = (uint64_t)memhold_mb() << 20;
    int step_mb = nvn_plat_flag("nvk_mem_hold_step_mb", 64);
    if (step_mb <= 0) step_mb = 64;
    const uint64_t step = (uint64_t)step_mb << 20;
    memhold_sleep(nvn_plat_flag("nvk_mem_hold_delay_s", 60));
    for (uint32_t k = 1; !atomic_load_explicit(&g_memhold_stop, memory_order_relaxed); k++) {
        const uint64_t made = (uint64_t)(k - 1) * step, bytes = total - made < step ? total - made : step;
        if (made >= total) break;
        char why[160] = "";
        struct memhold_blk *b = memhold_alloc(bytes, why, sizeof why);
        if (!b) {
            char m[224];
            snprintf(m, sizeof m, "显存占位：第 %u 块没占上，停在这里（%s）", k, why);
            nvn_plat_log(NVN_PLAT_LOG_RED, "mem", m);
            break;
        }
        volatile uint8_t *p = b->map;   // 每 4 KiB 页写 1 字节：落物理页
        for (uint64_t o = 0; o < b->bytes; o += 4096) p[o] = 0;
        pthread_mutex_lock(&g_memhold_mu);
        b->next = g_memhold_blks;
        g_memhold_blks = b;
        g_memhold_bytes += b->bytes;
        g_memhold_n++;
        const uint64_t held = g_memhold_bytes;
        const uint32_t n = g_memhold_n;
        pthread_mutex_unlock(&g_memhold_mu);
        pthread_mutex_lock(&g_ma_mu);
        const double acct = (double)g_ma_total / 1048576.0;
        pthread_mutex_unlock(&g_ma_mu);
        { char m[256];
          snprintf(m, sizeof m, "显存占位：第 %u 块 %.1f MiB（显存类型 %u，堆 %u），占位累计 %u 块 %.1f MiB / 计划 %.0f MiB，显存账 %.1f MiB",
                   k, (double)b->bytes / 1048576.0, b->type, b->heap, n, (double)held / 1048576.0, (double)total / 1048576.0, acct);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", m); }
        memhold_sleep(nvn_plat_flag("nvk_mem_hold_step_s", 2));
    }
    return NULL;
}
static void memhold_open(void) {
    if (memhold_mb() <= 0) return;
    atomic_store_explicit(&g_memhold_stop, 0, memory_order_relaxed);
    if (pthread_create(&g_memhold_tid, NULL, memhold_main, NULL)) {
        nvn_plat_log(NVN_PLAT_LOG_RED, "mem", "显存占位：线程没建起来，本局不占位");
        return;
    }
    atomic_store_explicit(&g_memhold_on, 1, memory_order_relaxed);
    { char m[224];
      snprintf(m, sizeof m, "显存占位：开（计划 %d MiB，堆 %d，%d 秒后起、每 %d 秒一块 %d MiB）", memhold_mb(),
               nvn_plat_flag("nvk_mem_hold_heap", -1), nvn_plat_flag("nvk_mem_hold_delay_s", 60),
               nvn_plat_flag("nvk_mem_hold_step_s", 2), nvn_plat_flag("nvk_mem_hold_step_mb", 64));
      nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", m); }
}
static void memhold_close(void) {   // 会话收尾最前面：先等占位线程退，再放占位块（设备还在）
    atomic_store_explicit(&g_memhold_stop, 1, memory_order_relaxed);
    if (atomic_exchange_explicit(&g_memhold_on, 0, memory_order_relaxed)) pthread_join(g_memhold_tid, NULL);
    pthread_mutex_lock(&g_memhold_mu);
    struct memhold_blk *b = g_memhold_blks;
    g_memhold_blks = NULL;
    g_memhold_bytes = 0;
    g_memhold_n = 0;
    pthread_mutex_unlock(&g_memhold_mu);
    while (b) {
        struct memhold_blk *nx = b->next;
        if (b->map) vkUnmapMemory(g.d, b->mem);
        vkDestroyBuffer(g.d, b->buf, NULL);
        vkFreeMemory(g.d, b->mem, NULL);
        free(b);
        b = nx;
    }
}
