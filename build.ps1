# Run in an x64 Visual Studio developer shell. All build output stays local.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Sdk,
    [Parameter(Mandatory)][string]$SdkSource,
    [Parameter(Mandatory)][string]$GameDir,
    [string]$Compiler = 'clang++.exe',
    [ValidateRange(1,64)][int]$Jobs = 4,
    [switch]$ConfigureOnly
)
$ErrorActionPreference = 'Stop'
function Invoke-BuildTool([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed ($LASTEXITCODE)" }
}
$Sdk = (Resolve-Path -LiteralPath $Sdk).Path
$SdkSource = (Resolve-Path -LiteralPath $SdkSource).Path
$GameDir = (Resolve-Path -LiteralPath $GameDir).Path
$Compiler = (Get-Command $Compiler -CommandType Application | Select-Object -First 1).Source
$cmake = (Get-Command cmake.exe -CommandType Application | Select-Object -First 1).Source
$ninja = (Get-Command ninja.exe -CommandType Application | Select-Object -First 1).Source
foreach ($p in @("$Sdk\bin\rexglue.exe","$SdkSource\src\graphics\plugin_main.cpp","$GameDir\default.xex","$GameDir\TransGame")) {
    if (!(Test-Path -LiteralPath $p)) { throw "Missing $p" }
}
$project = "$PSScriptRoot\foobar_deck"
$gpu = "$PSScriptRoot\gpu_plugin"
$launcher = "$PSScriptRoot\launcher"
$hostBuild = "$project\out"
$common = @('-G','Ninja','-DCMAKE_BUILD_TYPE=Release',"-DCMAKE_MAKE_PROGRAM=$ninja","-DCMAKE_CXX_COMPILER=$Compiler","-DCMAKE_PREFIX_PATH=$Sdk")
New-Item -Type Directory -Force "$launcher\out" | Out-Null
Invoke-BuildTool $Compiler @('-std=c++20','-O2','-fms-runtime-lib=static','-DUNICODE','-D_UNICODE',"$launcher\TF3Launcher.cpp",'-o',"$launcher\out\TF3Launcher.exe",'-luser32','-lgdi32','-lshell32','-ladvapi32','-lgdiplus','-lmsimg32','-lole32','-Wl,/SUBSYSTEM:WINDOWS')
& "$gpu\tf3_shaders\compile.ps1"
Invoke-BuildTool $cmake ($common + @('-S',$gpu,'-B',"$gpu\build","-DREX_SDK_SRC=$SdkSource"))
Invoke-BuildTool $cmake @('--build',"$gpu\build",'--parallel',$Jobs)
$manifest = "$project\foobar_manifest.toml"
$content = [IO.File]::ReadAllText("$manifest.in").Replace('@GAME_ROOT@',$GameDir.Replace('\','/'))
[IO.File]::WriteAllText($manifest,$content)
Push-Location $project
try {
    Invoke-BuildTool "$Sdk\bin\rexglue.exe" @('codegen',$manifest,'--force')
    & "$PSScriptRoot\tools\patch_pch.ps1" -Project $project
    & "$PSScriptRoot\tools\dcbt_pass.ps1" -Generated "$project\generated\default"
    (Get-Item "$project\generated\default\codegen.build.stamp").LastWriteTime = Get-Date
    Invoke-BuildTool $cmake ($common + @('-S',$project,'-B',$hostBuild))
    if ($ConfigureOnly) { return }
    Invoke-BuildTool $cmake @('--build',$hostBuild,'--parallel',$Jobs)
    Copy-Item "$gpu\out\rexgpu-xenos.dll","$launcher\out\TF3Launcher.exe" -Destination $hostBuild -Force
    if (!(Test-Path "$hostBuild\foobar.toml")) { Copy-Item "$project\deck\foobar.toml" $hostBuild }
    foreach ($name in 'foobar.exe','rexruntime.dll','rexgpu-xenos.dll','TF3Launcher.exe','foobar.toml') {
        Get-Item "$hostBuild\$name" | Select-Object Name,Length
    }
    Write-Host "Local build in $hostBuild. Put your own TF3 folder next to foobar.exe before launching."
} finally { Pop-Location }
