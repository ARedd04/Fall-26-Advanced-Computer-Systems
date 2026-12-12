# grant_large_pages.ps1 - one-time setup for 2 MB large pages (needs Administrator)
#
#   1. Open PowerShell with "Run as administrator", cd to this folder, then:
#        powershell -ExecutionPolicy Bypass -File .\grant_large_pages.ps1
#   2. Sign out of Windows and sign back in (rights are read at logon).
#   3. Check from a normal shell:  .\bin\a1bench.exe topo   -> "large pages usable: yes"
#
# Grants the current user the "Lock pages in memory" right (SeLockMemoryPrivilege),
# which VirtualAlloc(MEM_LARGE_PAGES) requires. Windows 10 Home has no secpol.msc, so
# bin\grant_lock_memory.exe calls the LSA API directly. whoami /priv will list the right
# as "Disabled"; that is normal - a1bench enables it for itself (AdjustTokenPrivileges).
# Without it every benchmark still runs, records "large pages unavailable", and writes
# 4K rows only (no silent fallback).
Set-Location $PSScriptRoot
$id = [Security.Principal.WindowsIdentity]::GetCurrent()
if (-not (New-Object Security.Principal.WindowsPrincipal $id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Warning "Not elevated. Re-run from an Administrator PowerShell."; exit 1
}
if (-not (Test-Path bin\grant_lock_memory.exe)) { & .\build.ps1 }
& .\bin\grant_lock_memory.exe
whoami /priv | Select-String "SeLockMemoryPrivilege"
Write-Host "Now sign out and back in, then run: .\bin\a1bench.exe topo"
