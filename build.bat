@echo off
setlocal
cd /d "%~dp0"

rem A PATH entry that ends in a stray quote breaks vcvars; drop any quotes.
set PATH=%PATH:"=%

rem Builds remote-play-bridge.exe with the Microsoft compiler.
rem Dependencies come from vcpkg (run once, see README):
rem   vcpkg install --triplet x64-windows-static

for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do (
    if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" (
        call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
        goto :found_vs
    )
)
:found_vs
if not defined VCINSTALLDIR (
    echo [Error] No MSVC environment found.
    exit /b 1
)

set "DEPS=%~dp0vcpkg_installed\x64-windows-static"
if not exist "%DEPS%\lib\libssl.lib" (
    echo [Error] Dependencies missing. Run: vcpkg install --triplet x64-windows-static
    exit /b 1
)
set "PKG_CONFIG=%DEPS%\tools\pkgconf\pkgconf.exe"
set "PKG_CONFIG_PATH=%DEPS%\lib\pkgconfig"
rem The nanopb generator starts protoc by name, so it has to be on PATH.
set "PATH=%~dp0vcpkg_installed\x64-windows\tools\protobuf;%PATH%"

rem The generator is Python and refuses a protobuf module older than protoc.
rem Give it its own environment instead of changing the machine's Python.
set "PYENV=%~dp0build_pyenv"
if not exist "%PYENV%\Scripts\python.exe" (
    python -m venv "%PYENV%"
    if errorlevel 1 exit /b 1
    "%PYENV%\Scripts\python.exe" -m pip install --quiet "protobuf>=7.37"
    if errorlevel 1 exit /b 1
)

cmake -S . -B build -G Ninja ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_PREFIX_PATH="%DEPS%" ^
    -DPKG_CONFIG_EXECUTABLE="%PKG_CONFIG%" ^
    -DPROTOC="%~dp0vcpkg_installed\x64-windows\tools\protobuf\protoc.exe" ^
    -DPYTHON_EXECUTABLE="%PYENV%\Scripts\python.exe" ^
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5
if errorlevel 1 exit /b 1

cmake --build build --target remote-play-bridge
if errorlevel 1 exit /b 1

echo [Build] build\remote-play-bridge.exe
