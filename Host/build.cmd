@echo off
rem Builds the x64 render host into build\x64-host\. build-local-x86.cmd runs
rem it after the DLL (the host links the DLL build's shader table).
rem Incremental: Host\host.mak lists the sources (one tree, two builds: the
rem shared files compile into the DLL too) and recompiles only objects whose
rem source or included headers changed.
rem SDKs (see BUILDING.md): each comes from its environment variable, else from
rem its folder under external\ in this checkout. None of them is part of this
rem repository; only their runtime DLLs and licence texts are copied next to
rem the host exe.
setlocal
pushd "%~dp0.." || exit /b 64
call :find_sdk DLSS_SDK EID3D11_DLSS_SDK "external\dlss" "include\nvsdk_ngx.h" || (popd & exit /b 65)
call :find_sdk FFX_SDK EID3D11_FFX_SDK "external\fidelityfx-sdk\Kits\FidelityFX" "api\include\ffx_api.h" || (popd & exit /b 70)
call :find_sdk NVAPI_SDK EID3D11_NVAPI_SDK "external\nvapi" "nvapi.h" || (popd & exit /b 72)
call :find_sdk AGILITY_SDK EID3D11_AGILITY_SDK "external\agility-sdk" "build\native\bin\x64\D3D12Core.dll" || (popd & exit /b 74)
call :find_sdk DXC_DIR EID3D11_DXC "external\dxc\bin\x64" "dxc.exe" || (popd & exit /b 68)
call :find_sdk RTXDI_SDK EID3D11_RTXDI_SDK "external\rtxdi" "Include\Rtxdi\RtxdiParameters.h" || (popd & exit /b 74)
set "VSDEV="
for %%E in (Community Professional Enterprise BuildTools) do if not defined VSDEV if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvarsall.bat" set "VSDEV=%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvarsall.bat"
if not defined VSDEV if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" set "VSDEV=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
call "%VSDEV%" x64 >nul || (popd & exit /b 2)
set "OBJ=build\x64-host\obj"
if not exist "%OBJ%" mkdir "%OBJ%"
rem Header dependencies from cl /sourceDependencies (Tools\write-build-deps.ps1).
powershell.exe -NoProfile -ExecutionPolicy Bypass -File Tools\write-build-deps.ps1 -Output "%OBJ%\deps.mak" -ObjectDirectories "%OBJ%" || (popd & exit /b 67)
rem The DXIL programs first: shader_embed splits them into dxil_part_0..15
rem (Tools\shader_embed.cpp kParts), one nmake each in parallel.
rem DXIL_STORE: compiled programs shared by builds, one folder per dxc version,
rem inside EID3D11_SHADER_STORE when it is set, else in this build folder.
for /f "usebackq delims=" %%V in (`powershell.exe -NoProfile -Command "$f = Get-Item '%DXC_DIR%\dxcompiler.dll'; $v = $f.VersionInfo; '{0}.{1}.{2}.{3}-{4}' -f $v.FileMajorPart, $v.FileMinorPart, $v.FileBuildPart, $v.FilePrivatePart, $f.Length"`) do set "DXC_VERSION=%%V"
if not defined DXC_VERSION (popd & exit /b 75)
if defined EID3D11_SHADER_STORE (set "DXIL_STORE=%EID3D11_SHADER_STORE%\dxil-%DXC_VERSION%") else set "DXIL_STORE=%CD%\build\x64-host\dxil-store-%DXC_VERSION%"
if not exist "%DXIL_STORE%" mkdir "%DXIL_STORE%"
echo DXIL store: %DXIL_STORE%
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$p = 0..15 | ForEach-Object { $i = New-Object Diagnostics.ProcessStartInfo 'nmake', \"/nologo /f Host\host.mak dxil_part_$_\"; $i.UseShellExecute = $false; [Diagnostics.Process]::Start($i) }; $p | ForEach-Object { $_.WaitForExit() }; exit @($p | Where-Object { $_.ExitCode -ne 0 }).Count" || (popd & exit /b 69)
nmake /nologo /f Host\host.mak
set "RESULT=%ERRORLEVEL%"
if "%RESULT%"=="0" copy /y "%DLSS_SDK%\lib\Windows_x86_64\rel\nvngx_dlss.dll" build\x64-host\ >nul || set "RESULT=66"
if "%RESULT%"=="0" copy /y "%DLSS_SDK%\lib\Windows_x86_64\rel\nvngx_dlssg.dll" build\x64-host\ >nul || set "RESULT=66"
if "%RESULT%"=="0" copy /y "%DLSS_SDK%\lib\Windows_x86_64\rel\nvngx_dlssd.dll" build\x64-host\ >nul || set "RESULT=66"
if "%RESULT%"=="0" copy /y "%DLSS_SDK%\LICENSE.txt" build\x64-host\nvidia_dlss_license.txt >nul || set "RESULT=66"
if "%RESULT%"=="0" copy /y "%FFX_SDK%\signedbin\amd_fidelityfx_loader_dx12.dll" build\x64-host\ >nul || set "RESULT=71"
if "%RESULT%"=="0" copy /y "%FFX_SDK%\signedbin\amd_fidelityfx_framegeneration_dx12.dll" build\x64-host\ >nul || set "RESULT=71"
if "%RESULT%"=="0" copy /y "%FFX_SDK%\signedbin\amd_fidelityfx_upscaler_dx12.dll" build\x64-host\ >nul || set "RESULT=71"
if "%RESULT%"=="0" copy /y "%FFX_SDK%\docs\license.md" build\x64-host\amd_fidelityfx_license.txt >nul || set "RESULT=71"
if "%RESULT%"=="0" copy /y "%NVAPI_SDK%\License.txt" build\x64-host\nvapi_license.txt >nul || set "RESULT=72"
if "%RESULT%"=="0" copy /y "%RTXDI_SDK%\LICENSE.txt" build\x64-host\nvidia_rtxdi_license.txt >nul || set "RESULT=74"
if "%RESULT%"=="0" if not exist build\x64-host\D3D12 mkdir build\x64-host\D3D12
if "%RESULT%"=="0" copy /y "%AGILITY_SDK%\build\native\bin\x64\D3D12Core.dll" build\x64-host\D3D12\ >nul || set "RESULT=74"
if "%RESULT%"=="0" copy /y "%AGILITY_SDK%\LICENSE.txt" build\x64-host\d3d12_agility_license.txt >nul || set "RESULT=74"
if "%RESULT%"=="0" call :list_rejected_dxil || set "RESULT=73"
popd
exit /b %RESULT%

rem Programs dxc rejected are empty .dxil files (their logs: dxil\log). Any
rem rejection fails the build (exit 73): D3D12 would draw those passes as the
rem missing-pipeline marker.
:list_rejected_dxil
setlocal EnableDelayedExpansion
set /a REJECTED=0
for %%F in (build\x64-host\dxil\X*.dxil) do if %%~zF==0 (
  set /a REJECTED+=1
  echo DXIL rejected by dxc: %%~nF ^(build\x64-host\dxil\log\%%~nF.txt^)
)
if !REJECTED! gtr 0 (
  echo DXIL: !REJECTED! program^(s^) rejected by dxc; build failed.
  endlocal
  exit /b 1
)
endlocal
exit /b 0

rem :find_sdk <variable> <environment variable> <default folder> <file it must hold>
:find_sdk
setlocal EnableDelayedExpansion
set "FOUND=!%~2!"
if not defined FOUND if exist "%~3\%~4" for %%D in ("%~3") do set "FOUND=%%~fD"
if not defined FOUND (
  echo %~1 not found: set %~2, or unpack it so that %~3\%~4 exists. See BUILDING.md. 1>&2
  endlocal
  exit /b 1
)
if not exist "!FOUND!\%~4" (
  echo %~2 is "!FOUND!" but "%~4" is not in it. See BUILDING.md. 1>&2
  endlocal
  exit /b 1
)
endlocal & set "%~1=%FOUND%"
exit /b 0
