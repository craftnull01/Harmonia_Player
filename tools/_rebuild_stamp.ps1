# 强制 reconfigure（刷新 esp_app_desc 里的编译时间戳）后再增量构建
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

$idf = "G:\work\esp\esp-idf\tools\idf.py"
$args = @("-B", "build\release",
          "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.release",
          "-D", "SDKCONFIG=build/release/sdkconfig")

& $py $idf @args reconfigure *>&1 | Select-Object -Last 5
"=== reconfigure exit: $LASTEXITCODE ==="
& $py $idf @args build *>&1 | Tee-Object -FilePath "G:\work\fake-pod-nano-new\build_release.log" |
    Select-Object -Last 12
"=== build exit: $LASTEXITCODE ==="
