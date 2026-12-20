# 用本机 ESP-IDF 6.1 的 python venv + riscv32 工具链编译 fake-pod-nano-new。
$ErrorActionPreference = "Continue"

$env:IDF_PATH            = "G:\work\esp\esp-idf"
$env:IDF_TOOLS_PATH      = "G:\work\esp\.espressif"
$env:IDF_PYTHON_ENV_PATH = "G:\work\esp\.espressif\python_env\idf6.1_py3.14_env"
$env:ESP_IDF_VERSION     = "6.1"
$env:PYTHONUTF8          = "1"

$py  = "G:\work\esp\.espressif\python_env\idf6.1_py3.14_env\Scripts\python.exe"
$bin = "G:\work\esp\.espressif\tools\riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\bin"
$env:PATH = "$bin;" +
            "G:\work\esp\.espressif\tools\ninja\1.12.1;" +
            "G:\work\esp\.espressif\tools\cmake\4.0.3\bin;" + $env:PATH

Set-Location "G:\work\fake-pod-nano-new"
chcp 65001 > $null
"gcc:   " + (& "$bin\riscv32-esp-elf-gcc.exe" -dumpversion)
"cmake: " + (& "G:\work\esp\.espressif\tools\cmake\4.0.3\bin\cmake.exe" --version | Select-Object -First 1)

& $py "G:\work\esp\esp-idf\tools\idf.py" -B build\verify build *>&1 |
    Tee-Object -FilePath "G:\work\fake-pod-nano-new\build_verify.log" | Select-Object -Last 45
"=== exit: $LASTEXITCODE ==="
