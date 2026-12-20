using System;
using System.IO;

namespace NightPlayerNanoInfoScanner.Core.Util
{
    /// <summary>
    /// 原子写：先写同目录 .tmp，再替换目标文件，最后把修改时间对齐为源文件。
    /// 扫描中途断电会留下 .tmp，但不会出现半截目标文件（.npd / .lrc 共用）。
    /// </summary>
    public static class AtomicFileWriter
    {
        public static void Write(string path, byte[] data, DateTime sourceLastWriteTime)
        {
            string directory = Path.GetDirectoryName(path);
            if (!string.IsNullOrEmpty(directory))
            {
                Directory.CreateDirectory(directory);
            }

            string tempPath = path + ".tmp";
            File.WriteAllBytes(tempPath, data);

            try
            {
                if (File.Exists(path))
                {
                    try
                    {
                        File.Replace(tempPath, path, null, ignoreMetadataErrors: true);
                    }
                    catch (PlatformNotSupportedException)
                    {
                        File.Delete(path);
                        File.Move(tempPath, path);
                    }
                    catch (IOException)
                    {
                        // 某些文件系统（FAT/exFAT）不支持 Replace，退化为删除+改名
                        File.Delete(path);
                        File.Move(tempPath, path);
                    }
                }
                else
                {
                    File.Move(tempPath, path);
                }
            }
            finally
            {
                if (File.Exists(tempPath))
                {
                    try
                    {
                        File.Delete(tempPath);
                    }
                    catch
                    {
                        // 忽略清理失败
                    }
                }
            }

            File.SetLastWriteTime(path, sourceLastWriteTime);
        }
    }
}
