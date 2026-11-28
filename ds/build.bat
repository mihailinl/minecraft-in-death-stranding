@echo off
rem Build ds\build\dsmc.addon64 (DSMC: Minecraft passthrough) with MSVC on Windows.
rem Needs third_party (tools\fetch_deps.ps1); finds the toolchain itself (common\build_addon.cmd).
setlocal
set "HERE=%~dp0"
call "%HERE%..\common\build_addon.cmd" "%HERE%build\dsmc.addon64" "%HERE%src" game guard log physics watch
