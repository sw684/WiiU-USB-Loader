@echo off
rem Drop one or more .wua files on this file. They go into the folder split_wua next to it, split into chunks if they
rem are too big for FAT32. The work is done by the PowerShell code below; nothing needs to be installed.
setlocal EnableExtensions DisableDelayedExpansion
title Split WUA
set "WUA_BAT=%~f0"
set WUA_ARGS=%*
rem Windows doesn't quote dropped names like A and B joined by an ampersand, so the arguments can be cut short.
rem The full command line still has them; PowerShell takes the names from there.
setlocal EnableDelayedExpansion
set "WUA_LINE=!cmdcmdline!"
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "& ([scriptblock]::Create(([IO.File]::ReadAllText($env:WUA_BAT) -split '(?m)^#POWERSHELL#')[1]))"
set "CODE=!errorlevel!"
echo.
pause
rem Not "exit /b": the rest of a cut-off name would run as a command
exit !CODE!

#POWERSHELL#
$ErrorActionPreference = 'Stop'
$ChunkSize = 4294901760L    # 4 GiB - 64 KiB; a FAT32 file must be smaller than 4 GiB
$GiB = 1GB
$out = Join-Path ([IO.Path]::GetDirectoryName($env:WUA_BAT)) 'split_wua'

# The dropped names: everything after this file's own (quoted) path on the command line
$text = "$env:WUA_ARGS"
$self = $env:WUA_BAT + '"'
$at = "$env:WUA_LINE".IndexOf($self, [StringComparison]::OrdinalIgnoreCase)
if ($at -ge 0) { $text = $env:WUA_LINE.Substring($at + $self.Length) -replace '"\s*$', '' }
# Taking off the last quote can leave the last name without its own closing quote, hence the "|$"
$files = @([regex]::Matches($text, '"([^"]+)(?:"|$)|([^\s"]+)') | ForEach-Object { $_.Groups[1].Value + $_.Groups[2].Value })
if ($files.Count -eq 0) {
    Write-Host 'Drop one or more .wua files on this file to split them.'
    exit 1
}

function Get-Problem($path, $size) {
    if ($size -lt 144) { return 'too small to be a .wua' }
    $f = [IO.File]::Open($path, 'Open', 'Read', 'Read')
    try {
        $b = New-Object byte[] 8
        [void]$f.Seek(-8, 'End')
        [void]$f.Read($b, 0, 8)
    } finally { $f.Dispose() }
    $hex = [BitConverter]::ToString($b) -replace '-', ''
    if ($hex.Substring(8) -ne '169F52D6') { return 'not a .wua (no ZArchive footer)' }
    if ($hex.Substring(0, 8) -ne '61BF3A01') { return 'unknown ZArchive version ' + $hex.Substring(0, 8) }
}

# Check everything before writing anything
$jobs = @(); $problems = @(); $targets = @{}; $need = 0L
foreach ($file in $files) {
    try {
        $src = [IO.Path]::GetFullPath($file)
        if (-not [IO.File]::Exists($src)) { $problems += "${file}: not a file"; continue }
        $size = (New-Object IO.FileInfo $src).Length
        $why = Get-Problem $src $size
        if ($why) { $problems += "${file}: $why"; continue }
        $name = [IO.Path]::GetFileName($src)
        if ($name -notlike '*.wua') { $name += '.wua' }    # the loader lists only names ending in .wua
        $target = Join-Path $out $name
        if ([IO.File]::Exists($target) -or [IO.Directory]::Exists($target)) { $problems += "$target already exists; delete it first"; continue }
        if ($targets.ContainsKey($target)) { $problems += "${file}: another dropped file has the same name"; continue }
        $targets[$target] = 1
        $jobs += [pscustomobject]@{ Src = $src; Name = $name; Target = $target; Size = $size }
        $need += $size
    } catch { $problems += "${file}: $($_.Exception.Message)" }
}
if ($problems.Count) {
    $problems | ForEach-Object { Write-Host "error: $_" -ForegroundColor Red }
    Write-Host 'Nothing was copied.'
    exit 1
}
try { $free = (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($out))).AvailableFreeSpace } catch { $free = $null }    # network folder
if ($free -ne $null -and $need -gt $free) {
    Write-Host ('error: not enough free space: {0:N2} GiB needed, {1:N2} GiB free' -f ($need / $GiB), ($free / $GiB)) -ForegroundColor Red
    exit 1
}

$buf = New-Object byte[] 8MB
foreach ($job in $jobs) {
    $count = [int][Math]::Ceiling([decimal]$job.Size / $ChunkSize)
    $split = $count -gt 1
    if ($split) { Write-Host ('{0}: {1:N2} GiB -> {2} chunks' -f $job.Name, ($job.Size / $GiB), $count) }
    else { Write-Host ('{0}: {1:N2} GiB, fits FAT32 -> one file' -f $job.Name, ($job.Size / $GiB)) }
    $written = @(); $complete = $false; $in = $null; $o = $null
    try {
        [void][IO.Directory]::CreateDirectory($(if ($split) { $job.Target } else { $out }))
        $in = [IO.File]::Open($job.Src, 'Open', 'Read', 'Read')
        $done = 0L; $clock = [Diagnostics.Stopwatch]::StartNew(); $last = -1000
        for ($i = 0; $i -lt $count; $i++) {
            $path = if ($split) { Join-Path $job.Target ('{0:D2}' -f $i) } else { $job.Target }
            $left = [Math]::Min($ChunkSize, $job.Size - $i * $ChunkSize)
            $written += $path
            $o = [IO.File]::Open($path, 'CreateNew', 'Write', 'None')
            while ($left -gt 0) {
                $n = $in.Read($buf, 0, [int][Math]::Min([long]$buf.Length, $left))
                if ($n -le 0) { throw "unexpected end of $($job.Src)" }
                $o.Write($buf, 0, $n)
                $left -= $n; $done += $n
                if ($clock.ElapsedMilliseconds - $last -ge 500 -or $done -eq $job.Size) {
                    $last = $clock.ElapsedMilliseconds
                    [Console]::Write(("`r  {0,5:N1}%  {1:N2} / {2:N2} GiB  {3:N0} MiB/s   " -f (100.0 * $done / $job.Size), ($done / $GiB),
                        ($job.Size / $GiB), ($done / 1MB / [Math]::Max(0.001, $clock.Elapsed.TotalSeconds))))
                }
            }
            $o.Flush($true); $o.Dispose(); $o = $null
        }
        $complete = $true
        Write-Host ''
    } catch {
        Write-Host ''
        Write-Host "error: $($_.Exception.Message)" -ForegroundColor Red
        exit 1
    } finally {
        if ($o) { $o.Dispose() }
        if ($in) { $in.Dispose() }
        if (-not $complete) {    # also after Ctrl+C: don't leave half a game behind
            $written | Where-Object { [IO.File]::Exists($_) } | ForEach-Object { [IO.File]::Delete($_) }
            if ($split -and [IO.Directory]::Exists($job.Target) -and -not [IO.Directory]::GetFileSystemEntries($job.Target)) { [IO.Directory]::Delete($job.Target) }
        }
    }
}
Write-Host ''
Write-Host "Done. The files are in $out"
Write-Host 'Copy everything in that folder to wiiu\games\ on the USB drive.'
exit 0
