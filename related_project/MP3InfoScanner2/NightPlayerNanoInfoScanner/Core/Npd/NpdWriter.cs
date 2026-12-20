using System;
using System.IO;
using NightPlayerNanoInfoScanner.Core.Util;

namespace NightPlayerNanoInfoScanner.Core.Npd
{
    public static class NpdWriter
    {
        /// <summary>
        /// 原子写：先写同目录 .tmp，再替换目标文件，最后把修改时间对齐为源文件。
        /// 旧工具是直接 File.Create 覆盖，扫描中途断电会留下半截 .npd。
        /// </summary>
        public static void WriteAtomic(string npdPath, byte[] data, DateTime sourceLastWriteTime)
        {
            AtomicFileWriter.Write(npdPath, data, sourceLastWriteTime);
        }
    }
}
