@echo off
rem Shared MSVC driver for every ReShade add-on in this repository.
rem   build_addon.cmd <output.addon64> <add-on src dir> [common module ...]
rem Compiles every .cpp in <add-on src dir> plus the named common\<module>.cpp files, with
rem common\ and third_party\ on the include path. Finds an x64 MSVC toolchain itself when cl
rem is not already on PATH (no Developer Command Prompt needed).
setlocal EnableDelayedExpansion
set "ROOT=%~dp0.."
for %%R in ("%ROOT%") do set "ROOT=%%~fR"
set "OUT=%~f1"
set "SRC=%~f2"
if "%OUT%"=="" goto usage
if "%SRC%"=="" goto usage
shift
shift
set "COMMON="
:args
if "%~1"=="" goto args_done
if not exist "%ROOT%\common\%~1.cpp" (
	echo ERROR: common module "%~1" not found: %ROOT%\common\%~1.cpp
	exit /b 1
)
set COMMON=!COMMON! "%ROOT%\common\%~1.cpp"
shift
goto args
:args_done

if not exist "%ROOT%\third_party\reshade-include\reshade.hpp" (
	echo third_party\reshade-include missing: run powershell -ExecutionPolicy Bypass -File tools\fetch_deps.ps1
	exit /b 1
)

where cl >nul 2>nul
if errorlevel 1 call :find_vc
where cl >nul 2>nul
if errorlevel 1 (
	echo ERROR: no x64 MSVC toolchain found. Install "Visual Studio Build Tools" with the C++ workload.
	exit /b 1
)

for %%F in ("%OUT%") do set "OUTDIR=%%~dpF"
for %%F in ("%OUT%") do set "OBJDIR=%%~dpFobj-%%~nF"
if not exist "%OBJDIR%" mkdir "%OBJDIR%"
cl /nologo /std:c++20 /O2 /EHsc /MT /LD /W3 /DNOMINMAX ^
	/I "%SRC%" /I "%ROOT%\common" /I "%ROOT%\third_party\reshade-include" /I "%ROOT%\third_party\imgui" ^
	"%SRC%\*.cpp" !COMMON! /Fo"%OBJDIR%\\" /Fe"%OUT%" /link
if errorlevel 1 exit /b 1
rd /s /q "%OBJDIR%" 2>nul
for %%F in ("%OUT%") do del /q "%%~dpnF.lib" "%%~dpnF.exp" 2>nul
echo built %OUT%
exit /b 0

:find_vc
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
	for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
		if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
	)
)
where cl >nul 2>nul
if not errorlevel 1 exit /b 0
for %%p in (
	"%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
	"%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
	"%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
	"%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
	"%ProgramFiles(x86)%\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
) do (
	where cl >nul 2>nul || if exist %%p call %%p >nul 2>nul
)
exit /b 0

:usage
echo usage: build_addon.cmd ^<output.addon64^> ^<add-on src dir^> [common module ...]
exit /b 1
