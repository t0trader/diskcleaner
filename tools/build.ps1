$ErrorActionPreference = 'Stop'
chcp 65001 | Out-Null
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
[Console]::InputEncoding = [System.Text.Encoding]::UTF8
[System.Environment]::SetEnvironmentVariable('VSLANG', '1033')

# 相对脚本定位项目根目录，避免硬编码绝对路径。
$projectRoot = Split-Path -Parent $PSScriptRoot

# 优先使用环境变量指定的 VS 安装，否则通过 vswhere 自动发现。
$vsPath = $env:VSTUDIO_INSTALL_PATH
if (-not $vsPath) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * `
            -requires Microsoft.Component.MSBuild `
            -property installationPath
    }
}
if (-not $vsPath -or -not (Test-Path $vsPath)) {
    throw 'Visual Studio installation not found. Set VSTUDIO_INSTALL_PATH to the VS install directory.'
}

$devShell = Join-Path $vsPath 'Common7\Tools\Launch-VsDevShell.ps1'
if (-not (Test-Path $devShell)) {
    throw "Launch-VsDevShell.ps1 not found under $vsPath"
}
& $devShell -VsInstallationPath $vsPath -Arch amd64 -SkipAutomaticLocation
if (-not $?) { throw 'Failed to initialize Visual Studio developer environment.' }

Set-Location $projectRoot
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build build --config Release
exit $LASTEXITCODE
