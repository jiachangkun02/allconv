param(
  [Parameter(Mandatory=$true)][ValidateSet("x86_64","aarch64")] [string] $Target,
  [Parameter(Mandatory=$true)] [string] $Directory
)
$ErrorActionPreference = "Stop"

function Invoke-MeiLiInterop {
  param([string] $Binary, [string] $TestName)
  # PowerShell can split an unquoted native argument at the dot in -test.v.
  $lines = & $Binary '-test.v' '-test.timeout=90s'
  $code = $LASTEXITCODE
  $lines | Write-Host
  if ($code -ne 0 -or -not ($lines -match "^--- PASS: $TestName ") -or
      ($lines -match '--- (FAIL|SKIP):')) {
    throw "$TestName did not complete successfully ($code)"
  }
}

$expected = if ($Target -eq "aarch64") { "Arm64" } else { "X64" }
$os = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString()
if ($os -ne $expected) { throw "Expected $expected host, got $os" }
Write-Host "Windows host $os. Expected PE target $Target."
$machine = if ($Target -eq "aarch64") { 0xaa64 } else { 0x8664 }
Push-Location -LiteralPath $Directory
try {
  foreach ($line in Get-Content -LiteralPath ".\SHA256SUMS") {
    if ($line -notmatch '^([a-fA-F0-9]{64})  ([a-zA-Z0-9_+.-]+\.(?:exe|dll))$') {
      throw "Unexpected checksums entry"
    }
    $hash, $name = $Matches[1], $Matches[2]
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $name).Hash -ne $hash) { throw "Checksum mismatch in $name" }
    $image = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $name).Path)
    $offset = [BitConverter]::ToInt32($image, 60)
    if ([BitConverter]::ToUInt16($image, $offset + 4) -ne $machine) { throw "Unexpected architecture of $name" }
  }
  & .\rtc_tests.exe --gtest_color=no --gtest_output=json:rtc.json
  if ($LASTEXITCODE -ne 0) { throw "RTC test failure ($LASTEXITCODE)" }
  $result = Get-Content -LiteralPath ".\rtc.json" -Raw | ConvertFrom-Json
  if ($result.tests -le 0 -or $result.failures -or $result.errors -or $result.disabled -or
      ($result.testsuites.testsuite | Where-Object { $_.status -ne 'RUN' -or $_.result -ne 'COMPLETED' })) { throw "Empty, skipped, disabled or failed RTC tests" }
  $cases = $result.testsuites.testsuite.name
  if ($cases -notcontains 'sctp_retransmits_one_lost_message_during_concurrent_echo' -or
      $cases -notcontains 'ice_restart_keeps_buffered_opus_on_the_nominated_relay') {
    throw "Missing SCTP or TURN coverage"
  }
  & .\rtc_data_benchmark.exe 4 128 128 8
  if ($LASTEXITCODE -ne 0) { throw "Concurrent echo failed ($LASTEXITCODE)" }
  & .\rtc_data_benchmark.exe 8 256 128 8
  if ($LASTEXITCODE -ne 0) { throw "Benchmark failed ($LASTEXITCODE)" }
  & .\rtc_data_benchmark.exe 16 32 2048 4
  if ($LASTEXITCODE -ne 0) { throw "Fragmented message benchmark failed ($LASTEXITCODE)" }
  $env:MEILI_RTC_CALLER = (Resolve-Path -LiteralPath ".\rtc_pion_caller.exe").Path
  Invoke-MeiLiInterop '.\pion.exe' 'TestSwitchFromUDPToTCP'
  if (Test-Path -LiteralPath ".\livekit.exe") {
    Invoke-MeiLiInterop '.\livekit.exe' 'TestMeiLiTransportWithLiveKit'
  }
} finally {
  Pop-Location
}
