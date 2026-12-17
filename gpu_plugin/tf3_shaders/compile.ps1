$fxc = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\*\x64\fxc.exe' | Sort-Object FullName | Select-Object -Last 1
$here = $PSScriptRoot
$out = Join-Path $here 'bytecode'
if (-not (Test-Path $out)) { New-Item -ItemType Directory -Path $out | Out-Null }
# Direct resolve variants: <mode>_<1x|msaa>, the order of tf3_direct::kVariantNames in
# d3d12_render_target_cache.cpp.
$jobs = @()
foreach ($m in @(@('color', 0, 0), @('depth', 1, 0), @('full64', 2, 0), @('full64_uint', 2, 1))) {
    foreach ($msaa in 0, 1) {
        $jobs += @{ Src = 'direct_resolve.cs.hlsl'; Name = "tf3_direct_resolve_$($m[0])_$(@('1x', 'msaa')[$msaa])_cs"
            Defs = @('/D', "XE_MODE=$($m[1])", '/D', "XE_UINT_SOURCE=$($m[2])", '/D', "XE_MSAA=$msaa") }
    }
}
# Write-back of texture-only resolves (d3d12_texture_cache.cpp), all kinds.
$jobs += @{ Src = 'write_back.cs.hlsl'; Name = 'tf3_write_back_cs'; Defs = @() }
if (!$fxc) { throw "Windows SDK fxc.exe was not found" }
foreach ($j in $jobs) {
    & $fxc.FullName /nologo /T cs_5_1 /E main /O3 @($j.Defs) /Vn $j.Name /Fh "$out\$($j.Name).h" "$here\$($j.Src)"
    if ($LASTEXITCODE -ne 0) { Write-Host "fxc failed: $($j.Name)" -ForegroundColor Red; exit 1 }
}
Get-ChildItem $out | Select-Object Name, Length
