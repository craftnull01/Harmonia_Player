// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 让 WinExe 在从命令行启动时还能往父控制台输出（--selftest / --probe / --flash 用）。
    /// 没有父控制台（从资源管理器双击）时静默跳过。
    /// </summary>
    public static class ConsoleIo
    {
        [DllImport("kernel32.dll")]
        private static extern bool AttachConsole(int processId);

        public static void Attach()
        {
            try
            {
                if (!AttachConsole(-1)) return;

                // 控制台默认是系统代码页（中文系统为 GBK），统一改成 UTF-8，
                // 否则中文日志在 cmd/PowerShell 里会是乱码
                Console.OutputEncoding = new UTF8Encoding(false);
                var stdout = new StreamWriter(Console.OpenStandardOutput(), new UTF8Encoding(false))
                {
                    AutoFlush = true,
                };
                Console.SetOut(stdout);
            }
            catch
            {
                // 没有控制台就只写日志文件
            }
        }
    }
}
