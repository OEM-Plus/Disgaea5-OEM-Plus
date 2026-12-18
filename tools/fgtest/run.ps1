# Runs fgtest with a given dxgi.dll next to it (the mod and 120 FPS on); prints its result and the mod's log.
#   run.ps1 -Dll <path to dxgi.dll> [-Seconds 12] [-Contexts 192] [-Extra "Key=Value`r`nKey=Value"] (keys under [FrameGen])
#     [-FrameGen 0] (120 FPS off) [-Fixes "StaleTransforms=0"] (keys under [Fixes]; fgtest's 3D shader is watched)
param([string]$Dll, [double]$Seconds = 12, [string]$Extra = "", [int]$Contexts = 192, [int]$FrameGen = 1, [string]$Fixes = "")
$d = Split-Path -Parent $MyInvocation.MyCommand.Path
Copy-Item $Dll "$d\dxgi.dll" -Force
$ini = "[Mod]`r`nEnable=1`r`n[FrameGen]`r`nEnable=$FrameGen`r`n$Extra`r`n[Fixes]`r`n$Fixes`r`nStaleTransformsShader=0`r`n[Debug]`r`nLogLevel=info`r`n"
[System.IO.File]::WriteAllText("$d\Disgaea5-Reforged.ini", $ini, [System.Text.Encoding]::ASCII)
Remove-Item "$d\Disgaea5-Reforged\Disgaea5-Reforged.log" -ErrorAction SilentlyContinue
$p = Start-Process -FilePath "$d\fgtest.exe" -ArgumentList "$Seconds $Contexts" -WorkingDirectory $d -NoNewWindow -PassThru -Wait -RedirectStandardOutput "$d\stdout.txt"
"exit code " + $p.ExitCode + " (0x" + ([uint32]$p.ExitCode).ToString('X8') + ")"
Get-Content "$d\stdout.txt" -ErrorAction SilentlyContinue
$log = "$d\Disgaea5-Reforged\Disgaea5-Reforged.log"
if (Test-Path $log) { Get-Content $log | Where-Object { $_ -match '120 FPS|ERROR|WARN|Stale transform' } | ForEach-Object { "  " + $_.Substring(0, [Math]::Min(260, $_.Length)) } } else { "log: none" }
