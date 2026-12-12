# Starts the ScopeOne bench build for the latency runs: the latency probe writes to data\probe.txt and,
# with SCOPEONE_LATENCY_FILE set, frames carry the time Micro-Manager received them. Python modules run
# in the same Python as the benches. The window is maximized, as the napari windows are.
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
# The Python with napari, pymmcore-plus and opencv: BENCH_PYTHON, or python on the PATH
$py = if ($env:BENCH_PYTHON) { $env:BENCH_PYTHON } else { (Get-Command python).Source }
$exe = "$repo\build\Release\ScopeOne.exe"
Get-Process ScopeOne, ScopeOne_DriverHost -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep 2
New-Item -ItemType Directory -Force "$PSScriptRoot\data" | Out-Null
$env:SCOPEONE_LATENCY_FILE = "$PSScriptRoot\data\probe.txt"
Remove-Item $env:SCOPEONE_LATENCY_FILE -ErrorAction SilentlyContinue
# The stages a processed frame passes (submit, pstart, pend, pflush), per frame index
$env:SCOPEONE_PATH_FILE = "$PSScriptRoot\data\path.txt"
Remove-Item $env:SCOPEONE_PATH_FILE -ErrorAction SilentlyContinue
$env:SCOPEONE_PYTHON = $py
$env:PYTHONPATH = "$repo\ScopeOneCore\python\scopeone\src"
$p = Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe) -PassThru
Remove-Item Env:PYTHONPATH, Env:SCOPEONE_LATENCY_FILE, Env:SCOPEONE_PATH_FILE
# Maximize the window and check that it is: a ShowWindow sent before the window exists did nothing,
# and a smaller window drew much faster than a maximized one on the 4K display. That it was maximized
# goes to data\scopeone_window.json for the results.
if (-not ("ScopeOneBench.Win" -as [type])) {
    Add-Type -Namespace ScopeOneBench -Name Win -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int c);
[DllImport("user32.dll")] public static extern bool IsZoomed(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
'@
}
$deadline = (Get-Date).AddSeconds(60)
do {
    Start-Sleep 2
    $p.Refresh()
    $h = $p.MainWindowHandle
    if ($h -ne [System.IntPtr]::Zero) {
        [ScopeOneBench.Win]::ShowWindow($h, 3) | Out-Null
        [ScopeOneBench.Win]::SetForegroundWindow($h) | Out-Null
    }
} until (($h -ne [System.IntPtr]::Zero -and [ScopeOneBench.Win]::IsZoomed($h)) -or (Get-Date) -gt $deadline)
if (-not [ScopeOneBench.Win]::IsZoomed($h)) {
    throw "The ScopeOne window could not be maximized"
}
Start-Sleep 2
@{ maximized = $true } | ConvertTo-Json -Compress | Set-Content "$PSScriptRoot\data\scopeone_window.json"
