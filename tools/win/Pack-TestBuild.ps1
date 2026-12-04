# Packs build\port\bin as a test build for one's own web server (launcher_update.h, installFromUrl): writes
# GHR-tester-<commit>-<commit time>.zip and latest.txt into -Out. Upload both into the folder that [Launcher] UpdateUrl
# names (replace latest.txt last); every GHR with that UpdateUrl installs the build at its next start.
#
#   powershell -ExecutionPolicy Bypass -File tools\win\Pack-TestBuild.ps1 -Out <folder> [-Url https://server/ghr/]
#
# The build is named after the commit it was built from (the build's own git_commit.h, not HEAD): commit, then build,
# then pack. -Url also goes into the zip's GHR.ini, so a fresh copy of the zip updates itself too.
param(
    [Parameter(Mandatory = $true)][string]$Out,
    [string]$Url = '',
    [string]$Repo = '',
    [string]$Bin = ''
)
$ErrorActionPreference = 'Stop'
if (-not $Repo) { $Repo = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..')).Path }
if (-not $Bin) { $Bin = Join-Path $Repo 'build\port\bin' }
$header = Join-Path $Repo 'build\port\src\kamite_generated\kamite\git_commit.h'
$text = [System.IO.File]::ReadAllText($header)
if ($text -notmatch 'KAMITE_GIT_COMMIT "([0-9a-f]{7,})"' ) { throw "no commit in $header (a build without git?)" }
$short = $Matches[1]
if ($text -notmatch 'KAMITE_GIT_TIME (\d+)ULL' -or $Matches[1] -eq '0') { throw "no commit time in $header" }
$time = $Matches[1]
if ("$(git -C $Repo status --porcelain --untracked-files=no)".Trim()) {
    Write-Warning "The checkout has uncommitted changes: the build is named $short all the same, and a PC that has $short already will not take it."
}

$root = Join-Path $env:TEMP "GHR-TestBuild-$short"
$stage = Join-Path $root 'God Hand Rearmed (test)'
Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
# Program files only, as Publish-Tester.ps1 packs them (no saves, logs, caches, disc data, symbols or dumps).
& robocopy $Bin $stage /E /NFL /NDL /NJH /NJS /NP /XD logs memcards mc0 mc1 states cases cache game_data game mods tools netplay coop_test shadercache_pcsx2 vu1_capture textures 'Texture Replacements' /XF *.pdb *.ilk *.exp *.lib *.log *.dat *.snap.bin *.state GHR.ini kamite.ini godhand.ini controls.ini kamite.exe godhand.exe pcsx2_gs_test.exe ps2_recomp.exe Replay-Cases.cmd README-FIRST.txt recomplauncher.json ram_*.bin gif_*.bin *_trace.txt update-cleanup.txt *.update-old* *.update-new | Out-Null
if ($LASTEXITCODE -ge 8) { throw "copying $Bin failed (robocopy $LASTEXITCODE)" }
# GHR.ini: the template with the players' values (as Publish-Tester.ps1), and the update URL.
$ini = [System.IO.File]::ReadAllText((Join-Path $Repo 'GHR.ini')).Replace("`r`n", "`n").Replace("`n", "`r`n")
$set = @{ 'Iso' = ''; 'Headless' = '0'; 'TimeLimitSeconds' = '0'; 'DumpOnTimeLimit' = '0'; 'Renderer' = 'pcsx2'; 'LogFile' = 'logs/kamite.log' }
foreach ($k in $set.Keys) { $ini = [regex]::Replace($ini, "(?m)^$k=[^\r\n]*", ($k + '=' + $set[$k]).Replace('$', '$$')) }
if ($Url) {
    $launcher = [regex]'(?m)^\[Launcher\]\r?$'
    if (-not $launcher.IsMatch($ini)) { throw 'GHR.ini has no [Launcher] section' }
    $ini = $launcher.Replace($ini, "[Launcher]`r`n# Test builds: installed at start from this folder (tools/win/Pack-TestBuild.ps1).`r`nUpdateUrl=$Url", 1)
}
[System.IO.File]::WriteAllText((Join-Path $stage 'GHR.ini'), $ini, (New-Object System.Text.UTF8Encoding $false))

New-Item -ItemType Directory -Path $Out -Force | Out-Null
$zipName = "GHR-tester-$short-$time.zip"
$zip = Join-Path $Out $zipName
Remove-Item -LiteralPath $zip -Force -ErrorAction SilentlyContinue
# '/' between folders, the stage folder on top (launcher_update.cpp drops a shared top folder).
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$src = (Get-Item -LiteralPath $stage).FullName.TrimEnd('\')
$top = (Split-Path -Leaf $src) + '/'
$archive = [System.IO.Compression.ZipFile]::Open($zip, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($item in Get-ChildItem -LiteralPath $src -Recurse -Force -File) {
        $name = $top + $item.FullName.Substring($src.Length + 1).Replace('\', '/')
        [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $item.FullName, $name, [System.IO.Compression.CompressionLevel]::Optimal)
    }
} finally { $archive.Dispose() }
[System.IO.File]::WriteAllText((Join-Path $Out 'latest.txt'), "$zipName`n")
Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
$mb = [math]::Round((Get-Item -LiteralPath $zip).Length / 1MB, 1)
Write-Host "Packed $zipName ($mb MB) and latest.txt in $Out"
