# Peak memory of one EdgeSlicer CLI run (Low RAM mode work, tests/design_low_memory_slicing.md).
#
#   pwsh tests/measure_lowram.ps1 -Exe C:/Dev/EdgeSlicerTest/<copy>/EdgeSlicer.exe -Work <scratch dir> -Name il_all `
#        -CliArgs --slice,0,<scratch copy of a project.3mf>[,--memory-mode,low]
#
# Runs the CLI with a scratch --datadir and --outputdir under -Work, at BelowNormal priority, samples it every
# -IntervalMs and prints one line: exit code, seconds, peak working set, peak private bytes and peak commit
# (PeakPagedMemorySize64, the number the design's targets use). -Trace also writes <Work>/trace_<Name>.csv
# (ms, clock, private MB, peak commit MB) to line up with the "memory step [...]" lines a --debug 4 run logs.
# Stops only the process it started, and only by waiting for it.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$Work,
  [Parameter(Mandatory = $true)][string]$Name,
  [string[]]$CliArgs = @(),
  [int]$IntervalMs = 100,
  [switch]$Trace
)
$ErrorActionPreference = "Stop"
$out = Join-Path $Work ("out_" + $Name)
$dd  = Join-Path $Work "datadir"
New-Item -ItemType Directory -Force $out | Out-Null
New-Item -ItemType Directory -Force $dd | Out-Null
$all = @("--outputdir", $out, "--datadir", $dd, "--allow-newer-file", "--no-thumbnails") + $CliArgs
$quoted = $all | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $Exe -ArgumentList ($quoted -join ' ') -PassThru -NoNewWindow `
     -RedirectStandardOutput (Join-Path $Work ("log_" + $Name + ".txt")) -RedirectStandardError (Join-Path $Work ("err_" + $Name + ".txt"))
try { $p.PriorityClass = "BelowNormal" } catch {}
$peakWS = 0; $peakPriv = 0; $peakCommit = 0
$rows = New-Object System.Collections.Generic.List[string]
$rows.Add("ms,clock,privMB,peakCommitMB")
while (-not $p.WaitForExit($IntervalMs)) {
  try {
    $p.Refresh()
    if ($p.PeakWorkingSet64 -gt $peakWS) { $peakWS = $p.PeakWorkingSet64 }
    if ($p.PrivateMemorySize64 -gt $peakPriv) { $peakPriv = $p.PrivateMemorySize64 }
    if ($p.PeakPagedMemorySize64 -gt $peakCommit) { $peakCommit = $p.PeakPagedMemorySize64 }
    if ($Trace) {
      $rows.Add(("{0},{1},{2},{3}" -f $sw.ElapsedMilliseconds, (Get-Date -Format "HH:mm:ss.fff"), [int]($p.PrivateMemorySize64 / 1MB), [int]($p.PeakPagedMemorySize64 / 1MB)))
    }
  } catch {}
}
if ($Trace) { [System.IO.File]::WriteAllLines((Join-Path $Work ("trace_" + $Name + ".csv")), $rows) }
$gc = (Get-ChildItem $out -Filter *.gcode -ErrorAction SilentlyContinue | Measure-Object -Property Length -Sum)
"{0,-20} exit={1} t={2}s peakWS={3:N0}MB peakPrivate={4:N0}MB peakCommit={5:N0}MB gcodes={6} gcodeMB={7:N1}" -f `
  $Name, $p.ExitCode, [int]($sw.ElapsedMilliseconds / 1000), ($peakWS / 1MB), ($peakPriv / 1MB), ($peakCommit / 1MB), $gc.Count, ($gc.Sum / 1MB)
