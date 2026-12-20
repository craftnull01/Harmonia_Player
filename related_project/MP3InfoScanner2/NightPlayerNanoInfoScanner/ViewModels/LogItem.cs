using System;
using System.Windows.Media;
using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.ViewModels
{
    public sealed class LogItem
    {
        private static readonly Brush InfoBrush = Freeze("#344054");
        private static readonly Brush SuccessBrush = Freeze("#127A46");
        private static readonly Brush WarningBrush = Freeze("#B54708");
        private static readonly Brush ErrorBrush = Freeze("#B42318");

        public LogLevel Level { get; }
        public string Message { get; }
        public DateTime Time { get; }

        public string TimeText => Time.ToString("HH:mm:ss");

        public Brush TextBrush
        {
            get
            {
                switch (Level)
                {
                    case LogLevel.Success: return SuccessBrush;
                    case LogLevel.Warning: return WarningBrush;
                    case LogLevel.Error: return ErrorBrush;
                    default: return InfoBrush;
                }
            }
        }

        public LogItem(LogLevel level, string message, DateTime time)
        {
            Level = level;
            Message = message;
            Time = time;
        }

        public LogItem(ScanLogEntry entry)
            : this(entry.Level, entry.Message, entry.Time)
        {
        }

        private static Brush Freeze(string hex)
        {
            var brush = new SolidColorBrush((Color)ColorConverter.ConvertFromString(hex));
            brush.Freeze();
            return brush;
        }
    }
}
