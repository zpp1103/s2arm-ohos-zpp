// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Ryujinx.Graphics.Nvdec.FFmpeg.H264;
using Ryujinx.Graphics.Video;
using System;
using System.Runtime.InteropServices;

namespace S2A.Android.Aot;

// Selected only by the OHOS composition root. Other hosts keep their decoder.
internal sealed unsafe class OhosH264Decoder : IH264Decoder
{
    [DllImport("s2a_native")] private static extern nint s2a_ohos_h264_open(int width, int height, out int hardware);
    [DllImport("s2a_native")] private static extern int s2a_ohos_h264_decode(nint handle, byte* data, int length, byte* i420, int capacity);
    [DllImport("s2a_native")] private static extern void s2a_ohos_h264_close(nint handle);

    private const int ProbeFrames = 33, SafeRefFrames = 16, GopCap = 16 << 20;
    private nint _handle;
    private int _width, _height;
    private readonly byte[] _params = new byte[0x800];
    private byte[] _packet = new byte[0x10000];
    private bool _hardware;

    // NVDEC 元数据里 NumRefFrames 恒 0，重建 SPS 若写死 16 会导致滑窗保留旧参考帧引发回绕花屏/宏块撕裂。
    // 与 Android AvcH264Decoder / Apple VideoToolboxH264Decoder 对齐：从 IDR 起探测真实 DPB 上限并重播 GOP。
    private byte[] _gop = Array.Empty<byte>();
    private int[] _gopEnds = Array.Empty<int>();
    private H264PictureInfo[] _gopInfo = Array.Empty<H264PictureInfo>();
    private int _gopLen, _gopCount;
    private bool _gopValid;
    private DpbProbe _dpb;
    private uint _refFrames = SafeRefFrames;
    private bool _noDpbLogged;

    public bool IsHardwareAccelerated => _hardware;
    public ISurface CreateSurface(int width, int height) => new OhosVideoSurface(width, height);

    public bool Decode(ref H264PictureInfo picture, ISurface output, ReadOnlySpan<byte> bitstream)
    {
        if (picture.FieldPicFlag || picture.MbAdaptiveFrameFieldFlag || picture.ChromaFormatIdc != 1)
            throw new NotSupportedException("OHOS H264: interlaced/field or non-4:2:0 NVDEC picture is not implemented.");
        var surface = (OhosVideoSurface)output;
        if (_handle == 0 || surface.Width != _width || surface.Height != _height)
        {
            Dispose();
            _handle = s2a_ohos_h264_open(surface.Width, surface.Height, out int hardware);
            if (_handle == 0) throw new NotSupportedException("OHOS H264: no system decoder with decoding-order output.");
            _hardware = hardware != 0; _width = surface.Width; _height = surface.Height;
            _dpb = default; _gopLen = _gopCount = 0; _gopValid = false; _refFrames = SafeRefFrames;
        }
        bool idr = HasIdr(bitstream);
        if (idr) { _dpb = default; _gopLen = _gopCount = 0; _gopValid = true; }
        if (_gopValid) Remember(ref picture, bitstream);
        int target = DpbStep(ref _dpb, picture.DpbRefFrames, IsReference(bitstream), (int)_refFrames);
        if (_dpb.Count == ProbeFrames && _dpb.Max == 0 && !_noDpbLogged)
        {
            _noDpbLogged = true;
            Console.Error.WriteLine($"[OHOS video] H264 dpb_probe: empty dpb after {ProbeFrames} frames, keeping refFrames={_refFrames}");
        }
        if (target != 0 && _gopValid)
        {
            _refFrames = (uint)target;
            Console.Error.WriteLine($"[OHOS video] H264 dpb_probe: refFrames={_refFrames} gopReplay={_gopCount - 1} size={_width}x{_height}");
            // 重建干净的硬件解码器上下文以彻底清空旧 DPB 状态
            Dispose();
            _handle = s2a_ohos_h264_open(_width, _height, out int hardware);
            if (_handle == 0) throw new NotSupportedException("OHOS H264: failed to reopen decoder for DPB replay.");
            _hardware = hardware != 0;
            for (int i = 0, start = 0; i < _gopCount - 1; start = _gopEnds[i++])
                SubmitFrame(_gopInfo[i], _gop.AsSpan(start, _gopEnds[i] - start), surface);
        }
        SubmitFrame(picture, bitstream, surface);
        return true;
    }

    private void SubmitFrame(H264PictureInfo info, ReadOnlySpan<byte> bitstream, OhosVideoSurface surface)
    {
        info.NumRefFrames = _refFrames;
        ReadOnlySpan<byte> headers = SpsAndPpsReconstruction.Reconstruct(ref info, _params);
        int length = checked(headers.Length + bitstream.Length);
        if (length > 64 * 1024 * 1024) throw new InvalidOperationException("OHOS H264 packet exceeds 64 MiB limit.");
        if (_packet.Length < length) Array.Resize(ref _packet, length);
        headers.CopyTo(_packet);
        bitstream.CopyTo(_packet.AsSpan(headers.Length));
        int rc;
        fixed (byte* data = _packet)
            rc = s2a_ohos_h264_decode(_handle, data, length, surface.Data, surface.Length);
        if (rc != 0) throw new InvalidOperationException($"OHOS H264 decode failed ({rc}); no frame was written to guest memory.");
    }

    private void Remember(ref H264PictureInfo info, ReadOnlySpan<byte> bitstream)
    {
        if (_gopLen + bitstream.Length > GopCap) { _gopValid = false; return; }
        if (_gopLen + bitstream.Length > _gop.Length) Array.Resize(ref _gop, Math.Max(Math.Max(_gop.Length * 2, 0x40000), _gopLen + bitstream.Length));
        if (_gopCount == _gopEnds.Length)
        {
            int size = Math.Max(_gopEnds.Length * 2, 64);
            Array.Resize(ref _gopEnds, size);
            Array.Resize(ref _gopInfo, size);
        }
        bitstream.CopyTo(_gop.AsSpan(_gopLen));
        _gopLen += bitstream.Length;
        _gopInfo[_gopCount] = info;
        _gopEnds[_gopCount++] = _gopLen;
    }

    internal struct DpbProbe
    {
        public uint Max, Last;
        public bool LastRef, Done;
        public int Count;
    }

    internal static int DpbStep(ref DpbProbe p, uint dpb, bool reference, int current)
    {
        int target = 0;
        if (p.Count++ > 0)
        {
            p.Max = Math.Max(p.Max, dpb);
            if (p.Max > current)
            {
                target = SafeRefFrames;
                p.Done = false;
            }
            else if (!p.Done && p.LastRef && dpb <= p.Last && p.Max != 0)
            {
                target = (int)Math.Min(p.Max, SafeRefFrames);
                p.Done = true;
            }
        }
        p.LastRef = reference;
        p.Last = dpb;
        return target == current ? 0 : target;
    }

    private static bool NextNal(ReadOnlySpan<byte> bs, ref int pos, out ReadOnlySpan<byte> nal)
    {
        nal = default;
        int i = pos;
        while (i + 2 < bs.Length && !(bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1)) i++;
        if (i + 3 >= bs.Length) { pos = bs.Length; return false; }
        int start = i + 3, end = start;
        while (end + 2 < bs.Length && !(bs[end] == 0 && bs[end + 1] == 0 && bs[end + 2] <= 1)) end++;
        if (end + 2 >= bs.Length) end = bs.Length;
        pos = end;
        while (end > start && bs[end - 1] == 0) end--;
        nal = bs[start..end];
        return nal.Length > 0;
    }

    internal static bool HasIdr(ReadOnlySpan<byte> bs)
    {
        int pos = 0;
        while (pos < bs.Length)
        {
            if (NextNal(bs, ref pos, out ReadOnlySpan<byte> nal) && (nal[0] & 31) == 5) return true;
        }
        return false;
    }

    internal static bool IsReference(ReadOnlySpan<byte> bs)
    {
        int pos = 0;
        while (pos < bs.Length)
        {
            if (NextNal(bs, ref pos, out ReadOnlySpan<byte> nal) && ((nal[0] & 31) == 1 || (nal[0] & 31) == 5)) return (nal[0] & 0x60) != 0;
        }
        return false;
    }

    public void Dispose()
    {
        if (_handle != 0) s2a_ohos_h264_close(_handle);
        _handle = 0;
    }
}

internal sealed unsafe class OhosVideoSurface : ISurface
{
    internal byte* Data;
    internal int Length { get; }
    public int Width { get; }
    public int Height { get; }
    public int Stride => Width;
    public int UvStride => Width / 2;
    public int UvWidth => Width / 2;
    public int UvHeight => Height / 2;
    public FrameField Field => FrameField.Progressive;
    public Plane YPlane => new((nint)Data, Width * Height);
    public Plane UPlane => new((nint)(Data + Width * Height), Width * Height / 4);
    public Plane VPlane => new((nint)(Data + Width * Height * 5 / 4), Width * Height / 4);
    internal OhosVideoSurface(int width, int height)
    {
        if (width <= 0 || height <= 0 || width > 8192 || height > 8192 || ((width | height) & 1) != 0)
            throw new ArgumentOutOfRangeException(nameof(width), "OHOS video requires bounded even dimensions.");
        Width = width; Height = height; Length = checked(width * height * 3 / 2);
        Data = (byte*)NativeMemory.Alloc((nuint)Length);
        if (Data == null) throw new OutOfMemoryException();
    }
    public void Dispose() { NativeMemory.Free(Data); Data = null; }
}
