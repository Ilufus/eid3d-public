@echo off
rem Builds ddraw.dll (32-bit), its shader table and the x64 render host.
rem Run from any prompt: it finds Visual Studio 2022 itself. See BUILDING.md
rem for the SDKs the x64 host needs. Outputs: build\x86\Release\ddraw.dll and
rem build\x64-host\ (eid3d11_x64_host.exe and its runtime DLLs).
setlocal EnableDelayedExpansion
if not defined EID3D11_BUILD_IN_ROOT (
  set "EID3D11_BUILD_IN_ROOT=1"
  pushd "%~dp0" || exit /b 64
  call "%~f0" %*
  set "EID3D11_BUILD_RESULT=!ERRORLEVEL!"
  popd
  exit /b !EID3D11_BUILD_RESULT!
)
rem The build stamp: the Git commit when this folder is a Git checkout (with
rem "-modified" when it has local changes), else "unversioned".
set "EID3D11_COMMIT=unversioned"
if exist .git (
  for /f %%i in ('git rev-parse --verify HEAD 2^>nul') do set "EID3D11_COMMIT=%%i"
  set "EID3D11_DIRTY="
  for /f "delims=" %%i in ('git status --porcelain --untracked-files^=no 2^>nul') do set "EID3D11_DIRTY=1"
  if defined EID3D11_DIRTY set "EID3D11_COMMIT=!EID3D11_COMMIT!-modified"
)
echo Build stamp: %EID3D11_COMMIT%
if not exist build\x86\Release\obj mkdir build\x86\Release\obj
if not exist build\x86\Release\shader_embed_obj mkdir build\x86\Release\shader_embed_obj
rem Incremental: build-local-x86.mak lists the DLL sources (the shader table
rem generator builds from the same list) and recompiles only objects whose
rem source, included headers (deps.mak, from cl /sourceDependencies) or flags
rem changed. The stamp reaches build_version.cpp only.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File Tools\write-build-deps.ps1 -Output build\x86\Release\deps.mak -ObjectDirectories build\x86\Release\obj,build\x86\Release\shader_embed_obj || exit /b 148
set "VSDEV="
for %%E in (Community Professional Enterprise BuildTools) do if not defined VSDEV if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvarsall.bat" set "VSDEV=%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvarsall.bat"
if not defined VSDEV if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" set "VSDEV=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
if not exist "%VSDEV%" (
  echo Visual Studio 2022 with the C++ x86/x64 tools not found. 1>&2
  exit /b 2
)
call "%VSDEV%" x86 >nul || exit /b 3
set "EID3D11_STAMPED_COMMIT="
if exist build\x86\Release\build_commit.txt set /p EID3D11_STAMPED_COMMIT=<build\x86\Release\build_commit.txt
if /i not "%EID3D11_STAMPED_COMMIT%"=="%EID3D11_COMMIT%" (echo %EID3D11_COMMIT%)>build\x86\Release\build_commit.txt
rem Shader bytecode: the production program list compiled once (incremental over
rem the previous table) and linked into the DLL as the EID3D11_SHADERS resource.
nmake /nologo /f build-local-x86.mak build\x86\Release\shader_embed.exe || exit /b 149
rem EID3D11_PRESET_CACHE=1 also writes the shipped presets' specialised shaders
rem into build\x86\Release\eid3d11_shader_cache (for packaged builds).
rem EID3D11_SHADER_STORE (optional): a folder of compiled programs shared by
rem several checkouts, so a second checkout does not recompile them.
if defined EID3D11_SHADER_STORE echo Shader store: %EID3D11_SHADER_STORE%
set "EID3D11_EMBED_ARGS="
if "%EID3D11_PRESET_CACHE%"=="1" set "EID3D11_EMBED_ARGS=--preset-cache"
set "EID3D11_TABLE=build\x86\Release\eid3d11_shaders.bin"
if exist "%EID3D11_TABLE%" copy /y "%EID3D11_TABLE%" "%EID3D11_TABLE%.previous" >nul || exit /b 150
rem --dxil-sources: the same program list for the x64 host's DXIL table (Host\host.mak runs dxc.exe on it).
if not exist build\x64-host mkdir build\x64-host
build\x86\Release\shader_embed.exe %EID3D11_TABLE% %EID3D11_EMBED_ARGS% --dxil-sources build\x64-host\dxil || exit /b 150
rem The same table again keeps the previous file and its time, so the resource
rem and the DLL and host links that take it stay current.
if exist "%EID3D11_TABLE%.previous" (
  fc /b "%EID3D11_TABLE%" "%EID3D11_TABLE%.previous" >nul && (move /y "%EID3D11_TABLE%.previous" "%EID3D11_TABLE%" >nul) || del "%EID3D11_TABLE%.previous"
)
nmake /nologo /f build-local-x86.mak || exit /b 4
if "%EID3D11_SKIP_HOST%"=="1" (
  echo EID3D11_SKIP_HOST=1: the x64 render host was not built.
  exit /b 0
)
rem The x64 render host (Direct3D 12, DLSS, FSR 3), in its own toolchain shell.
cmd /c Host\build.cmd || exit /b 166
endlocal
