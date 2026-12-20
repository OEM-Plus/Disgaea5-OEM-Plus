# Runs loadtest with a given dxgi.dll (the mod switched off in an ini of its own); prints the result and the log it left.
#   run.ps1 -Dll <path to dxgi.dll>
param([string]$Dll)
$d = Split-Path -Parent $MyInvocation.MyCommand.Path
$ini = "[Mod]`r`nEnable=0`r`n"
[System.IO.File]::WriteAllText("$d\Disgaea5-OEM-Plus.ini", $ini, [System.Text.Encoding]::ASCII)
Remove-Item "$d\Disgaea5-OEM-Plus\Disgaea5-OEM-Plus.log" -ErrorAction SilentlyContinue
$p = Start-Process -FilePath "$d\loadtest.exe" -ArgumentList "`"$Dll`"" -NoNewWindow -PassThru -Wait -RedirectStandardOutput "$d\stdout.txt"
"exit code " + $p.ExitCode + " (0x" + ([uint32]$p.ExitCode).ToString('X8') + ")"
Get-Content "$d\stdout.txt" -ErrorAction SilentlyContinue
$log = "$d\Disgaea5-OEM-Plus\Disgaea5-OEM-Plus.log"
if (Test-Path $log) { "log: " + (Get-Item $log).Length + " bytes"; Get-Content $log | ForEach-Object { "  " + $_.Substring(0, [Math]::Min(170, $_.Length)) } } else { "log: none" }
