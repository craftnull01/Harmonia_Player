// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Windows;
using System.Windows.Resources;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 安装器的「品牌」配置：窗口标题、目标设备名、各页文案、图标与图片。
    ///
    /// 数据来源分两层：
    ///   1. 编进 exe 的 <c>branding.json</c>（默认值，见项目根的同名文件）；
    ///   2. 固件包 <c>manifest.json</c> 的 <c>installer</c> 段（打包脚本从同一个
    ///      branding.json 写入，也可以事后手改——重开安装器即生效）。
    ///
    /// 因此把安装器改造成别的项目的安装器，只要改配置 + 换 assets 里的图标/图片，
    /// 不需要改 C# 代码；文本里的 <c>{product}</c> / <c>{device}</c> / <c>{version}</c>
    /// / <c>{chip}</c> / <c>{port}</c> 会按当前固件包替换。
    /// </summary>
    public sealed class InstallerBranding
    {
        // ⚠ 下面的默认值与 branding.json 保持一致：正常运行时一定会被嵌入的那份覆盖，
        //   这里只是「资源读不出来」时的兜底。改文案请改 branding.json。
        public string InstallerExeName = "NightPlayer安装工具.exe";
        public string WindowTitle = "{product} 固件安装工具";
        public string TargetDeviceName = "FakePodNano Pro";
        public string Icon = "/Assets/icon.ico";
        public string BannerImage = "/Assets/nightplayer_banner.png";
        public string ConnectionGuideImage = "/Assets/img_flip_usbc.png";
        public string ConnectionGuide =
            "请将 {device} 插入到电脑。若已经连接，请拔掉后等待 5 秒重新插入。\n若没有检测到，请将 USB Type-C 换一个面插入。";
        public string WelcomeTitle = "安装 {product} 固件";
        public string WelcomeBody = "开始安装前，建议拔掉电脑上的其它非必要设备，并关闭其它程序。";
        public string ConnectTitle = "将 {device} 连接到电脑";
        public string ConnectWaiting = "正在等待 {device}…";
        public string ConfirmTitle = "确认端口信息";
        public string AckSettings = "我确认刷入可能会丢失现有其它固件的设置信息（从 {product} 升级不会丢失设置）";
        public string AckDevice = "我确认连接的设备是 {device}";
        public string EraseNvs = "清空 NVS 分区（删除 {product} 的设置数据）";
        public string ProbeConfirm = "将读取 {port} 上的芯片信息，{device} 会被重启一次。\n\n是否继续？";
        public string FinishTitle = "安装完成";
        public string FinishBody = "设备已经重启到新固件。";

        /// <summary>固件产品名（来自 manifest.product），供 {product} 展开。</summary>
        public string Product = "NightPlayer";

        /// <summary>固件版本（如 2.0.0.0-alpha-3），供 {version} 展开。</summary>
        public string Version = "";

        /// <summary>目标芯片（大写，如 ESP32S31），供 {chip} 展开。</summary>
        public string Chip = "";

        private static InstallerBranding _embedded;

        /// <summary>
        /// 取一份默认品牌配置。第一次调用时解析嵌入 exe 的 branding.json，
        /// 之后复用（返回副本，避免调用方修改污染默认值）。
        /// </summary>
        public static InstallerBranding CreateDefault()
        {
            if (_embedded == null)
            {
                var brand = new InstallerBranding();
                brand.Apply(ReadEmbedded());
                _embedded = brand;
            }
            return _embedded.Copy();
        }

        /// <summary>默认配置 + 固件包 manifest 的 installer 段覆盖。</summary>
        public static InstallerBranding Load(FirmwarePackage package)
        {
            InstallerBranding brand = CreateDefault();
            if (package == null) return brand;

            if (!string.IsNullOrEmpty(package.Product)) brand.Product = package.Product;
            brand.Version = package.DisplayVersion ?? "";
            brand.Chip = ChipDisplayName(package.Chip);
            brand.Apply(package.InstallerConfig);
            return brand;
        }

        /// <summary>
        /// manifest 里的 chip 是 esptool 的写法（esp32s31），界面上给人看要加连字符：
        /// esp32s31 → ESP32-S31、esp32c6 → ESP32-C6，认不出来就原样大写。
        /// </summary>
        public static string ChipDisplayName(string chip)
        {
            string upper = (chip ?? "").Trim().ToUpperInvariant();
            if (upper.StartsWith("ESP32") && upper.Length > 5 && !upper.Contains("-"))
            {
                string suffix = upper.Substring(5);   // S31 / C6 / P4 / H2 …
                if (suffix.Length >= 2)
                {
                    return "ESP32-" + suffix;
                }
            }
            return upper;
        }

        /// <summary>把文案里的占位符换成当前项目的实际值。</summary>
        public string Expand(string template, string port = null)
        {
            if (string.IsNullOrEmpty(template)) return "";
            string text = template
                .Replace("{product}", Product)
                .Replace("{device}", TargetDeviceName)
                .Replace("{version}", Version)
                .Replace("{chip}", Chip);
            if (!string.IsNullOrEmpty(port)) text = text.Replace("{port}", port);
            return text;
        }

        public InstallerBranding Copy()
        {
            return (InstallerBranding)MemberwiseClone();
        }

        // ====================================================================
        // 读取
        // ====================================================================
        /// <summary>读嵌入 exe 的 branding.json；读不到返回 null（用字段默认值）。</summary>
        private static Dictionary<string, object> ReadEmbedded()
        {
            try
            {
                StreamResourceInfo info = Application.GetResourceStream(
                    new Uri("branding.json", UriKind.Relative));
                if (info == null) return null;
                using (var reader = new StreamReader(info.Stream, Encoding.UTF8))
                {
                    return JsonParser.Parse(reader.ReadToEnd()) as Dictionary<string, object>;
                }
            }
            catch
            {
                // 资源缺失/损坏不应该让安装器打不开：退回字段里的默认值
                return null;
            }
        }

        /// <summary>用一层 JSON 覆盖当前值（缺字段/空字符串都保持原值）。</summary>
        private void Apply(Dictionary<string, object> map)
        {
            if (map == null) return;
            InstallerExeName = Str(map, "installer_exe_name", InstallerExeName);
            WindowTitle = Str(map, "window_title", WindowTitle);
            TargetDeviceName = Str(map, "target_device_name", TargetDeviceName);
            Icon = Str(map, "icon", Icon);
            BannerImage = Str(map, "banner_image", BannerImage);
            ConnectionGuideImage = Str(map, "connection_guide_image", ConnectionGuideImage);
            ConnectionGuide = Str(map, "connection_guide", ConnectionGuide);
            WelcomeTitle = Str(map, "welcome_title", WelcomeTitle);
            WelcomeBody = Str(map, "welcome_body", WelcomeBody);
            ConnectTitle = Str(map, "connect_title", ConnectTitle);
            ConnectWaiting = Str(map, "connect_waiting", ConnectWaiting);
            ConfirmTitle = Str(map, "confirm_title", ConfirmTitle);
            AckSettings = Str(map, "ack_settings", AckSettings);
            AckDevice = Str(map, "ack_device", AckDevice);
            EraseNvs = Str(map, "erase_nvs", EraseNvs);
            ProbeConfirm = Str(map, "probe_confirm", ProbeConfirm);
            FinishTitle = Str(map, "finish_title", FinishTitle);
            FinishBody = Str(map, "finish_body", FinishBody);
        }

        private static string Str(Dictionary<string, object> map, string key, string fallback)
        {
            string value = Json.Str(map, key, null);
            return string.IsNullOrEmpty(value) ? fallback : value;
        }
    }
}
