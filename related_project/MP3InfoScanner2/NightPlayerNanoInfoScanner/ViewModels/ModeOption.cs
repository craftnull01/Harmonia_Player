using NightPlayerNanoInfoScanner.Core.Models;

namespace NightPlayerNanoInfoScanner.ViewModels
{
    /// <summary>下拉框里的扫描模式项。</summary>
    public sealed class ModeOption
    {
        public string Name { get; }
        public ScanMode Value { get; }

        public ModeOption(string name, ScanMode value)
        {
            Name = name;
            Value = value;
        }

        public override string ToString()
        {
            return Name;
        }
    }
}
