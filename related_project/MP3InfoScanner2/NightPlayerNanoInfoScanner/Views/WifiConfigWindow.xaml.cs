using System;
using System.IO;
using System.Windows;
using NightPlayerNanoInfoScanner.Services;

namespace NightPlayerNanoInfoScanner.Views
{
    public partial class WifiConfigWindow : Window
    {
        private readonly string _libraryRoot;

        public WifiConfigWindow(string libraryRoot)
        {
            InitializeComponent();
            _libraryRoot = libraryRoot;
            PathText.Text = PlayerConfigService.GetWifiConfigPath(libraryRoot);
            LoadExisting();
        }

        private void LoadExisting()
        {
            try
            {
                PlayerConfigService.Load(_libraryRoot, out string ssid, out string password, out string ntp);
                SsidBox.Text = ssid;
                PasswordBox.Password = password;
                NtpBox.Text = ntp;
            }
            catch (Exception ex)
            {
                MessageDialog.Warning(this, "读取现有配置失败：" + ex.Message);
            }
        }

        private void OnSaveClick(object sender, RoutedEventArgs e)
        {
            string ssid = SsidBox.Text.Trim();
            string password = PasswordBox.Password;
            string ntp = NtpBox.Text.Trim();

            if (string.IsNullOrWhiteSpace(ssid))
            {
                MessageDialog.Warning(this, "请输入 WiFi 名称。");
                SsidBox.Focus();
                return;
            }
            if (ssid.Length > 32)
            {
                MessageDialog.Warning(this, "WiFi 名称不得超过 32 位。");
                return;
            }
            if (string.IsNullOrEmpty(password))
            {
                MessageDialog.Warning(this, "请输入 WiFi 密码。");
                PasswordBox.Focus();
                return;
            }
            if (password.Length < 8 || password.Length > 64)
            {
                MessageDialog.Warning(this, "WiFi 密码长度必须在 8–64 位之间。");
                return;
            }
            if (ntp.Length > 64)
            {
                MessageDialog.Warning(this, "NTP 服务器地址不得超过 64 位。");
                return;
            }

            try
            {
                if (!Directory.Exists(_libraryRoot))
                {
                    MessageDialog.Warning(this, "音乐库目录不存在：" + _libraryRoot);
                    return;
                }

                PlayerConfigService.Save(_libraryRoot, ssid, password, ntp);
                MessageDialog.Info(this, "已写入 " + PlayerConfigService.GetWifiConfigPath(_libraryRoot), "保存成功");
                DialogResult = true;
                Close();
            }
            catch (Exception ex)
            {
                MessageDialog.Error(this, "保存失败：" + ex.Message);
            }
        }
    }
}

