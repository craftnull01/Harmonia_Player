using System;
using System.Collections.Generic;

namespace NightPlayerNanoInfoScanner.Core.Models
{
    /// <summary>
    /// 一个音频文件解析出的“原始标签”信息（与格式无关）。
    /// 解析器只负责如实给出标签值，标题/副标题/回放增益的业务规则在扫描器里统一处理。
    /// </summary>
    public sealed class AudioTagInfo
    {
        public string FormatName = "";

        /// <summary>ID3v2 主版本（2/3/4）；WAV 的 ID3 块同样适用。无 ID3 时为 0。</summary>
        public int Id3Version;

        /// <summary>是否读到了任意一种标签结构（ID3v2 / ID3v1 / RIFF INFO）。</summary>
        public bool HasAnyTag;

        public string Title = "";
        public string Artist = "";
        public string Album = "";

        /// <summary>ReplayGain 曲目增益（dB）；null 表示标签里没有。</summary>
        public double? ReplayGainDb;

        /// <summary>ReplayGain 原始文本，便于日志/排查（例如 "-8.84 dB"）。</summary>
        public string ReplayGainRaw = "";

        /// <summary>内嵌歌词原文（ID3 USLT/SYLT、Vorbis LYRICS、MP4 ©lyr 等）；没有则为空。</summary>
        public string LyricsText = "";

        /// <summary>歌词来源（USLT:chi / SYLT:chi / VORBIS:LYRICS / ©lyr），便于日志排查。</summary>
        public string LyricsSource = "";

        /// <summary>内嵌图片候选（按标签顺序，最多保留若干张）。</summary>
        public List<CoverCandidate> Pictures = new List<CoverCandidate>();

        /// <summary>解析过程中的非致命提示（例如“压缩帧已跳过”）。</summary>
        public List<string> Notes = new List<string>();
    }

    public sealed class CoverCandidate
    {
        public byte[] Data;
        public string Mime = "";
        public string Description = "";
        public byte PictureType;

        public CoverCandidate(byte[] data, string mime, string description, byte pictureType)
        {
            Data = data;
            Mime = mime ?? "";
            Description = description ?? "";
            PictureType = pictureType;
        }
    }
}
