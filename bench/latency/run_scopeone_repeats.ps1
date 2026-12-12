# ScopeOne part of run_repeats.ps1 alone: a fresh, maximized ScopeOne for each size, tags _r1, _r2, ...
param([int]$Repeats = 3, [int]$First = 1)
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
# The Python with napari, pymmcore-plus and opencv: BENCH_PYTHON, or python on the PATH
$py = if ($env:BENCH_PYTHON) { $env:BENCH_PYTHON } else { (Get-Command python).Source }
$src = "$repo\ScopeOneCore\python\scopeone\src"
Set-Location $PSScriptRoot
foreach ($r in $First..($First + $Repeats - 1)) {
    $env:BENCH_TAG = "_r$r"
    "== repeat $r $(Get-Date -Format HH:mm)"
    foreach ($n in 512, 1024, 2048) {
        & "$PSScriptRoot\start_scopeone_latency.ps1"
        $env:PYTHONPATH = $src
        & $py scopeone_live.py $n 2>&1 | Select-String "^scopeone|Error|Traceback" | ForEach-Object Line
        Get-Process ScopeOne, ScopeOne_DriverHost -ErrorAction SilentlyContinue | Stop-Process -Force
    }
}
"done $(Get-Date -Format HH:mm)"
