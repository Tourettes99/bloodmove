param(
    [switch]$Opt = $true,
    [string]$Out = ".\bloodmove.exe"
)
$msvc = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207"
$sdk = "C:\Program Files (x86)\Windows Kits\10"
$ver = "10.0.26100.0"
$env:LIB = "$msvc\lib\x64;$sdk\Lib\$ver\ucrt\x64;$sdk\Lib\$ver\um\x64"
$env:INCLUDE = "$msvc\include;$sdk\Include\$ver\ucrt;$sdk\Include\$ver\um;$sdk\Include\$ver\shared"

Push-Location $PSScriptRoot
$optArg = if ($Opt) { @("--opt", "3") } else { @() }
blood build bloodmove.main @optArg -o $Out
$rc = $LASTEXITCODE
Pop-Location
if ($rc -ne 0) {
    exit $rc
}
Write-Host "Built $Out successfully!"
