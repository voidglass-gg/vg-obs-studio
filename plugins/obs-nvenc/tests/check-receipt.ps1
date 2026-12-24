# Run from a VS x64 developer prompt, with a built RelWithDebInfo fork.
param([Parameter(Mandatory)][string]$Build, [Parameter(Mandatory)][string]$Output)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../../..").Path
$runtime = (Resolve-Path "$Build/rundir/RelWithDebInfo").Path
$lib = (Resolve-Path "$Build/libobs/RelWithDebInfo/obs.lib").Path
$config = (Resolve-Path "$Build/config").Path
$work = (New-Item -ItemType Directory -Path $Output).FullName
Copy-Item "$runtime/bin/64bit/*.dll", "$runtime/bin/64bit/obs-nvenc-test.exe", "$runtime/obs-plugins/64bit/obs-nvenc.dll" $work
New-Item -ItemType Directory "$work/data" | Out-Null
Copy-Item "$runtime/data/obs-plugins/obs-nvenc" "$work/data" -Recurse
Push-Location $work
$oldIn = $env:VG_NVENC_RECEIPT_IN
$oldOut = $env:VG_NVENC_RECEIPT_OUT
try {
    cl.exe /nologo /std:c++17 /EHsc /MD /utf-8 /DNOMINMAX "/I$config" "/I$root/libobs" "/I$root/deps/w32-pthreads" "$PSScriptRoot/receipt-host.cpp" $lib
    if ($LASTEXITCODE) {throw 'fixture build'}
    function Invoke-ReceiptTest([string]$Name,[string]$Source,[string]$Expected) {
        $env:VG_NVENC_RECEIPT_IN = if ($Source) {"$work/$Source.json"} else {$null}
        $env:VG_NVENC_RECEIPT_OUT = if ($Name -ne 'legacy') {"$work/$Name.json"} else {$null}
        & ./receipt-host.exe *> "$Name.log"
        $code = $LASTEXITCODE
        $events = Get-Content "$Name.log" | Where-Object {$_ -match 'VGStartup|probe status='}
        $events | Write-Host
        if ($code -or !($events -match "probe status=verified path=$Expected codecs=1[01][01]")) {throw "load $Name ($code)"}
        $probes = @($events -match 'nvenc_probe helper=').Count
        if ($probes -ne [int]($Expected -eq 'probe')) {throw "probes $Name"}
        if ($Name -ne 'legacy') {
            $r = Get-Content "$Name.json" -Raw | ConvertFrom-Json
            if ($r.schema -ne 1 -or $r.status -ne 'verified' -or !$r.h264 -or $r.caps -match 'luid|sessions|utilisation|device\.') {throw "facts $Name"}
        }
    }
    Invoke-ReceiptTest cold '' probe
    Invoke-ReceiptTest reused cold hit
    if ((Get-FileHash cold.json).Hash -ne (Get-FileHash reused.json).Hash) {throw 'modified receipt'}
    $stale = Get-Content cold.json -Raw | ConvertFrom-Json
    $stale.driver = '0'
    $stale | ConvertTo-Json -Compress | Set-Content stale.json -Encoding utf8NoBOM
    Invoke-ReceiptTest refreshed stale probe
    '{"schema":1' | Set-Content partial.json -Encoding utf8NoBOM
    Invoke-ReceiptTest repaired partial probe
    Invoke-ReceiptTest legacy '' probe
} finally {
    $env:VG_NVENC_RECEIPT_IN = $oldIn
    $env:VG_NVENC_RECEIPT_OUT = $oldOut
    Pop-Location
}
