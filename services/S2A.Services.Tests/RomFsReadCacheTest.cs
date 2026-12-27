// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using LibHac;
using LibHac.Fs;
using System;
using System.IO;
using System.Threading.Tasks;
using Path = System.IO.Path;

namespace S2A.Services.Tests
{
    // 镜像读块缓存（RomFsIndex.HandleRange：≤ 64 KB、不跨 128 KB 块的读先整块读进 64 个槽之一再拷）：读回的字节与文件逐字节相同。
    //   期望值不跑被测实现：文件内容 = 本测按下标算的固定字节 Pat(i)，每次读的期望由同一公式直接算。
    //   ① 块内小读、跨块读（走直读）、> 64 KB 大读、读到文件尾的半块；② 同槽换块（块 0 与块 64 映射同一槽，文件 > 8 MB）后读回仍对；
    //   ③ 8 线程同时随机读 4000 次全对；④ 越界读回 OutOfRange
    public static partial class Program
    {
        [SoloTest("--romfs-read-cache")]
        public static int RomFsReadCacheTest()
        {
            string root = Path.Combine(Path.GetTempPath(), $"s2a_romfs_cache_{Environment.ProcessId}");
            int failures = 0;
            void Check(string name, string expected, string actual)
            {
                bool ok = expected == actual;
                if (!ok) failures++;
                Console.WriteLine($"{name}：期望 {expected} → 实 {actual} {(ok ? "✓" : "✗")}");
            }
            static byte Pat(long i) => (byte)((i * 31 + (i >> 9) * 7 + 13) % 251);
            const long Size = 9L * 1024 * 1024 + 12345;   // 9 MB 多一点：超过 64 槽 × 128 KB，且尾块不满
            const int Blk = 128 * 1024;
            try
            {
                Directory.CreateDirectory(root);
                string path = Path.Combine(root, "pattern.std");
                byte[] all = new byte[Size];
                for (long i = 0; i < Size; i++) all[i] = Pat(i);
                File.WriteAllBytes(path, all);

                using IStorage s = RomFsIndex.OpenStd(path);   // 没有覆盖层：整个文件直接交（HandleRange）
                // 返回第一个不对的下标，全对返回 -1
                long Bad(long off, int len)
                {
                    byte[] got = new byte[len];
                    Result r = s.Read(off, got);
                    if (r.IsFailure()) return -2;
                    for (int k = 0; k < len; k++) if (got[k] != Pat(off + k)) return off + k;
                    return -1;
                }
                // ①
                Check("块内小读（块 0 开头 16 字节）", "-1", Bad(0, 16).ToString());
                Check("块内小读（同块再读，命中缓存）", "-1", Bad(100, 4000).ToString());
                Check("块内 64 KB 整读", "-1", Bad(Blk + 1000, 65536).ToString());
                Check("跨块读（走块缓存拆分）", "-1", Bad(Blk - 10, 20).ToString());
                Check("大于 64 KB 的读（走直读）", "-1", Bad(3L * Blk + 5, 65537).ToString());
                long crossBad = -1;
                for (int i = 0; i < 32; i++)
                {
                    long b = Bad(Blk + 0x14200L + i * 65536L, 65536);
                    if (b != -1) { crossBad = b; break; }
                }
                Check("非对齐 64 KB 连续顺序读 32 次（反复跨块）", "-1", crossBad.ToString());
                long tail = (Size / Blk) * Blk;
                Check("跨到尾块半块里读", "-1", Bad(tail - 1024, 2048).ToString());
                Check("尾块半块里读到文件尾", "-1", Bad(Size - 300, 300).ToString());
                Check("尾块开头读", "-1", Bad(tail, 64).ToString());
                // ②
                Check("块 64（与块 0 同槽）", "-1", Bad(64L * Blk + 77, 512).ToString());
                Check("换块后回读块 0", "-1", Bad(33, 512).ToString());
                Check("再读块 64", "-1", Bad(64L * Blk + 4096, 1024).ToString());
                // ③
                long firstBad = -1; int bads = 0;
                Parallel.For(0, 8, t =>
                {
                    Random rnd = new(1000 + t);
                    for (int n = 0; n < 500; n++)
                    {
                        int len = 1 + rnd.Next(65536);
                        long off = (long)(rnd.NextDouble() * (Size - len));
                        long b = Bad(off, len);
                        if (b != -1) { System.Threading.Interlocked.Increment(ref bads); System.Threading.Interlocked.CompareExchange(ref firstBad, b, -1); }
                    }
                });
                Check("8 线程随机读 4000 次：不对的次数", "0", $"{bads}（首个 {firstBad}）".Replace($"（首个 -1）", ""));
                // ④
                Check("越界读回 OutOfRange", "True", ResultFs.OutOfRange.Includes(s.Read(Size - 4, new byte[8])).ToString());

                // ⑤ 统计口径单测：块命中率分子分母必须同为块查询单位（跨块双命中不得 > 100%，直读不进块查询分母）
                using IStorage st = RomFsIndex.OpenStd(path);
                byte[] tmp16 = new byte[16];
                byte[] tmpCross = new byte[20];
                byte[] tmpBig = new byte[65537];
                st.Read(0, tmp16);          // blk0 miss
                st.Read(100, tmp16);        // blk0 hit
                st.Read(Blk, tmp16);        // blk1 miss (warm blk1 for cross-hit)
                st.Read(Blk - 10, tmpCross);// cross blk0+blk1 -> 2 block lookups, 2 block hits
                st.Read(3L * Blk, tmpBig);  // >64KB direct read -> 0 block lookups
                bool okStats = RomFsIndex.TryGetHandleRangeStats(st, out var stSnap);
                Check("统计快照可读", "True", okStats.ToString());
                Check("请求口径(reads/cached/direct/cross)", "5/4/1/1", $"{stSnap.Reads}/{stSnap.CachedReads}/{stSnap.DirectReads}/{stSnap.CrossReads}");
                Check("块口径(lookups/hits/pct)", "5/3/60.0", $"{stSnap.BlockLookups}/{stSnap.BlockHits}/{stSnap.BlockHitPct:0.0}");
            }
            finally { if (Directory.Exists(root)) Directory.Delete(root, true); }
            return failures == 0 ? 0 : 1;
        }
    }
}
