# Makes the release zip for players: dist\Disgaea5-Reforged-<version>.zip, one folder holding
#   Disgaea5-Reforged-Setup.exe   the front end (finds the game, 60 or 120 FPS, install / update / uninstall)
#   mod\dxgi.dll                  the mod
#   README.txt                    from tools\release\README.txt, with the version
#   THIRD-PARTY-NOTICES.txt       MinHook's and Dear ImGui's licences (both are in the DLL)
# The version is the project's (CMakeLists.txt). It prints the SHA256 of the DLL and of the zip, to publish with it.
#   tools\release\package.ps1 [-SkipDllBuild]
# -SkipDllBuild packages build\RelWithDebInfo\dxgi.dll as it is (the build that was tested) instead of building it.
param([switch]$SkipDllBuild)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo

$version = ([regex]'project\(\w+\s+VERSION\s+([\d.]+)').Match((Get-Content CMakeLists.txt -Raw)).Groups[1].Value
if (-not $version) { throw "No project version in CMakeLists.txt" }
$commit = (git rev-parse --short HEAD).Trim()
$dirty = @(git status --porcelain -- src CMakeLists.txt tools/setup tools/release)
if ($dirty.Count -gt 0) {
    $commit += " plus uncommitted changes"
    Write-Warning ("Packaging uncommitted changes:`n" + ($dirty -join "`n"))
}

if (-not $SkipDllBuild) {
    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
    if (-not $cmake) {
        $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
        $cmake = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    }
    & $cmake --build --preset release
    if ($LASTEXITCODE) { throw "The mod did not build" }
}
$dll = "build\RelWithDebInfo\dxgi.dll"
if (-not (Test-Path $dll)) { throw "There is no $dll" }
$info = (Get-Item $dll).VersionInfo
if ($info.ProductName -ne 'Disgaea5-Reforged') { throw "$dll is not the mod (product '$($info.ProductName)')" }
if ($info.ProductVersion -ne $version) { throw "$dll is version $($info.ProductVersion), the project ${version}: build it again" }

cmd /c "tools\setup\build.bat $version"
if ($LASTEXITCODE) { throw "The setup did not build" }

$name = "Disgaea5-Reforged-$version"
$stage = Join-Path $repo "dist\$name"
$zip = Join-Path $repo "dist\$name.zip"
# (a setup window opened from the folder keeps its exe locked: the folder would be left half deleted)
$open = @(Get-Process 'Disgaea5-Reforged-Setup' -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$stage\*" })
if ($open.Count) { throw "The setup is open from $stage. Close it, then run this again." }
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
if (Test-Path $zip) { Remove-Item $zip -Force }
New-Item -ItemType Directory "$stage\mod" -Force | Out-Null
Copy-Item build\Disgaea5-Reforged-Setup.exe $stage
Copy-Item $dll "$stage\mod\dxgi.dll"

function Write-Text($path, $text) {   # CRLF, ASCII (Notepad on any Windows)
    [IO.File]::WriteAllText($path, ($text -replace "`r`n", "`n" -replace "`n", "`r`n"), [Text.Encoding]::ASCII)
}
$dllHash = (Get-FileHash $dll -Algorithm SHA256).Hash
$readme = (Get-Content tools\release\README.txt -Raw).Replace('{VERSION}', $version)
Write-Text "$stage\README.txt" $readme
$notices = "Disgaea 5 Reforged uses the following libraries. Their licences require these notices.`n`n" +
           "=== MinHook (https://github.com/TsudaKageyu/minhook) ===`n`n" + (Get-Content external\minhook\LICENSE.txt -Raw).TrimStart([char]0xFEFF) + "`n`n" +
           "=== Dear ImGui (https://github.com/ocornut/imgui) ===`n`n" + (Get-Content external\imgui\LICENSE.txt -Raw)
Write-Text "$stage\THIRD-PARTY-NOTICES.txt" $notices

Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
# (entry by entry: Windows PowerShell's ZipFile.CreateFromDirectory writes "\" into the names, which other unzip
# tools take as part of a file name; the zip standard's separator is "/")
$fs = [IO.File]::Open($zip, [IO.FileMode]::CreateNew)
$archive = New-Object IO.Compression.ZipArchive($fs, [IO.Compression.ZipArchiveMode]::Create)
try {
    Get-ChildItem $stage -Recurse -File | ForEach-Object {
        $entry = $name + '/' + $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $_.FullName, $entry, [IO.Compression.CompressionLevel]::Optimal)
    }
} finally { $archive.Dispose(); $fs.Dispose() }

"Package: $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 2)) MB)"
"  mod\dxgi.dll  SHA256 $dllHash"
"  zip           SHA256 $((Get-FileHash $zip -Algorithm SHA256).Hash)"
"  built from    $commit"
