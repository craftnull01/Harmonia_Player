using System;
using System.Globalization;
using System.Windows;
using System.Windows.Data;
using System.Windows.Media;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.Views.Converters
{
    /// <summary>true → Visible，false → Collapsed。</summary>
    public sealed class BooleanToVisibilityConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return value is bool b && b ? Visibility.Visible : Visibility.Collapsed;
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return value is Visibility v && v == Visibility.Visible;
        }
    }

    /// <summary>false → Visible，true → Collapsed。</summary>
    public sealed class InverseBooleanToVisibilityConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return value is bool b && b ? Visibility.Collapsed : Visibility.Visible;
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return value is Visibility v && v != Visibility.Visible;
        }
    }

    public sealed class InverseBooleanConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return !(value is bool b && b);
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return !(value is bool b && b);
        }
    }

    /// <summary>空字符串 → Collapsed，用于“副标题为空时不显示那一行”。</summary>
    public sealed class EmptyStringToVisibilityConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            return string.IsNullOrWhiteSpace(value as string) ? Visibility.Collapsed : Visibility.Visible;
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        {
            throw new NotSupportedException();
        }
    }

    internal static class LogPalette
    {
        public static readonly Brush Info = Freeze("#2F6BFF");
        public static readonly Brush InfoBg = Freeze("#EDF2FF");
        public static readonly Brush Success = Freeze("#12A150");
        public static readonly Brush SuccessBg = Freeze("#E9F9F0");
        public static readonly Brush Warning = Freeze("#E07B00");
        public static readonly Brush WarningBg = Freeze("#FFF6E8");
        public static readonly Brush Error = Freeze("#E23B3B");
        public static readonly Brush ErrorBg = Freeze("#FDEEEE");
        public static readonly Brush Text = Freeze("#1B1F27");

        private static Brush Freeze(string hex)
        {
            var brush = new SolidColorBrush((Color)ColorConverter.ConvertFromString(hex));
            brush.Freeze();
            return brush;
        }
    }

    public sealed class LogLevelToBrushConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            switch (value is LogLevel level ? level : LogLevel.Info)
            {
                case LogLevel.Success: return LogPalette.Success;
                case LogLevel.Warning: return LogPalette.Warning;
                case LogLevel.Error: return LogPalette.Error;
                default: return LogPalette.Info;
            }
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
            => throw new NotSupportedException();
    }

    public sealed class LogLevelToBackgroundConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            switch (value is LogLevel level ? level : LogLevel.Info)
            {
                case LogLevel.Success: return LogPalette.SuccessBg;
                case LogLevel.Warning: return LogPalette.WarningBg;
                case LogLevel.Error: return LogPalette.ErrorBg;
                default: return LogPalette.InfoBg;
            }
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
            => throw new NotSupportedException();
    }

    public sealed class LogLevelToLabelConverter : IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        {
            switch (value is LogLevel level ? level : LogLevel.Info)
            {
                case LogLevel.Success: return "完成";
                case LogLevel.Warning: return "警告";
                case LogLevel.Error: return "错误";
                default: return "信息";
            }
        }

        public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
            => throw new NotSupportedException();
    }
}
