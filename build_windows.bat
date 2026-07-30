@echo off
setlocal EnableExtensions EnableDelayedExpansion

for %%I in ("%~dp0.") do set "ROOT=%%~fI"
cd /d "%ROOT%"
title iPak Unpacker - Release Builder

set "POWERSHELL=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
set "USE_COLOR=0"
if exist "%POWERSHELL%" set "USE_COLOR=1"

set "BUILD_DIR=%ROOT%\build"
set "OBJECT_DIR=%BUILD_DIR%\obj"
set "DIST_DIR=%ROOT%\dist"
set "BUILD_LOG=%BUILD_DIR%\build.log"
set "SOURCE_DIR=%ROOT%\src"
set "MINILZO_DIR=%ROOT%\third_party\minilzo"
set "NAMES_DIR=%ROOT%\iPak_Utils"
set "ICON_FILE=%ROOT%\resources\app.ico"
set "COMPILER="
set "COMPILER_LABEL="
set "PUSHD_ACTIVE=0"

for %%I in ("%ICON_FILE%") do set "ICON_NATIVE=%%~fI"
set "ICON_RC=!ICON_NATIVE:\=/!"

cls
call :banner
call :status "CHECK" "Looking for a supported C/C++ compiler" "cyan"
call :detect_compiler
if not defined COMPILER goto :missing_compiler
call :status "READY" "Compiler detected: !COMPILER_LABEL!" "green"

call :status "CHECK" "Validating source files and name databases" "cyan"
call :validate_project
if errorlevel 1 goto :failed
call :status "READY" "All required project files are available" "green"

call :status "CLEAN" "Preparing build folders" "blue"
if exist "%BUILD_DIR%" rmdir /S /Q "%BUILD_DIR%"
if exist "%DIST_DIR%" rmdir /S /Q "%DIST_DIR%"
mkdir "%OBJECT_DIR%" || goto :failed
mkdir "%DIST_DIR%" || goto :failed

>"%BUILD_LOG%" echo iPak Unpacker build log
>>"%BUILD_LOG%" echo Compiler: !COMPILER_LABEL!
>>"%BUILD_LOG%" echo Project: %ROOT%
>>"%BUILD_LOG%" echo.

if /I "%COMPILER%"=="MSVC" call :build_msvc
if /I "%COMPILER%"=="MINGW" call :build_mingw
if errorlevel 1 goto :compile_failed

call :status "PACK" "Creating the release package" "magenta"
call :package_release
if errorlevel 1 goto :package_failed

if "%PUSHD_ACTIVE%"=="1" (
    popd
    set "PUSHD_ACTIVE=0"
)

call :status "CLEAN" "Removing temporary compiler files" "blue"
rmdir /S /Q "%BUILD_DIR%"
if exist "%BUILD_DIR%" goto :cleanup_failed

echo.
call :status "READY" "iPak_Unpacker.exe built successfully" "green"
call :status "OUTPUT" "%DIST_DIR%" "cyan"
echo.
set "PRINT_TEXT=Press Any Key to Close..."
set "PRINT_COLOR=White"
call :print_color
pause >nul
exit /b 0

:banner
set "PRINT_TEXT=+======================================================================+"
set "PRINT_COLOR=Cyan"
call :print_color
set "PRINT_TEXT=|                    iPak Unpacker  //  Created by MJ                  |"
set "PRINT_COLOR=Magenta"
call :print_color
set "PRINT_TEXT=+======================================================================+"
set "PRINT_COLOR=Cyan"
call :print_color
echo.
exit /b 0

:status
set "STATUS_TAG=%~1      "
set "STATUS_TAG=!STATUS_TAG:~0,6!"
set "PRINT_COLOR=White"
if /I "%~3"=="cyan" set "PRINT_COLOR=Cyan"
if /I "%~3"=="blue" set "PRINT_COLOR=Blue"
if /I "%~3"=="magenta" set "PRINT_COLOR=Magenta"
if /I "%~3"=="green" set "PRINT_COLOR=Green"
if /I "%~3"=="yellow" set "PRINT_COLOR=Yellow"
if /I "%~3"=="red" set "PRINT_COLOR=Red"
set "PRINT_TEXT=  [!STATUS_TAG!] %~2"
call :print_color
exit /b 0

:print_color
if "%USE_COLOR%"=="1" (
    "%POWERSHELL%" -NoLogo -NoProfile -NonInteractive -Command "Write-Host $env:PRINT_TEXT -ForegroundColor $env:PRINT_COLOR"
) else (
    echo(!PRINT_TEXT!
)
exit /b 0

:detect_compiler
where cl.exe >nul 2>&1
if not errorlevel 1 (
    set "COMPILER=MSVC"
    set "COMPILER_LABEL=Microsoft Visual C++"
    exit /b 0
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%I"
    if defined VSROOT if exist "!VSROOT!\VC\Auxiliary\Build\vcvars64.bat" (
        call "!VSROOT!\VC\Auxiliary\Build\vcvars64.bat" >nul
        where cl.exe >nul 2>&1
        if not errorlevel 1 (
            set "COMPILER=MSVC"
            set "COMPILER_LABEL=Microsoft Visual C++"
            exit /b 0
        )
    )
)

where g++.exe >nul 2>&1 || exit /b 0
where gcc.exe >nul 2>&1 || exit /b 0
where windres.exe >nul 2>&1 || exit /b 0
set "COMPILER=MINGW"
set "COMPILER_LABEL=MinGW-w64"
exit /b 0

:validate_project
for %%F in (
    "%SOURCE_DIR%\app\main.cpp"
    "%SOURCE_DIR%\formats\pc_ipak.cpp"
    "%SOURCE_DIR%\formats\pc_ipak.hpp"
    "%SOURCE_DIR%\formats\xbox_ipak.cpp"
    "%SOURCE_DIR%\formats\xbox_ipak.hpp"
    "%SOURCE_DIR%\formats\greenlight_ipak.cpp"
    "%SOURCE_DIR%\formats\greenlight_ipak.hpp"
    "%SOURCE_DIR%\names\image_names.cpp"
    "%SOURCE_DIR%\names\image_names.hpp"
    "%MINILZO_DIR%\minilzo.c"
    "%ICON_FILE%"
    "%NAMES_DIR%\image_names.csv"
) do (
    if not exist "%%~fF" (
        call :status "ERROR" "Missing required file: %%~fF" "red"
        exit /b 1
    )
)

if not exist "%NAMES_DIR%\*.tilk" (
    call :status "ERROR" "No .tilk databases were found in %NAMES_DIR%" "red"
    exit /b 1
)
exit /b 0

:package_release
copy /Y "%OBJECT_DIR%\iPak_Unpacker.exe" "%DIST_DIR%\iPak_Unpacker.exe" >nul || exit /b 1
copy /Y "%ROOT%\README.md" "%DIST_DIR%\README.md" >nul || exit /b 1
copy /Y "%ROOT%\LICENSE" "%DIST_DIR%\LICENSE" >nul || exit /b 1
mkdir "%DIST_DIR%\iPak_Utils" >nul 2>&1 || exit /b 1

set /A TILK_COUNT=0
for %%F in ("%NAMES_DIR%\*.tilk") do (
    copy /Y "%%~fF" "%DIST_DIR%\iPak_Utils\%%~nxF" >nul || exit /b 1
    set /A TILK_COUNT+=1
)
copy /Y "%NAMES_DIR%\image_names.csv" "%DIST_DIR%\iPak_Utils\image_names.csv" >nul || exit /b 1

if !TILK_COUNT! LEQ 0 exit /b 1
if not exist "%DIST_DIR%\iPak_Unpacker.exe" exit /b 1
if not exist "%DIST_DIR%\iPak_Utils\image_names.csv" exit /b 1
call :status "DONE" "Release package created successfully" "green"
exit /b 0


:build_msvc
pushd "%OBJECT_DIR%" || exit /b 1
set "PUSHD_ACTIVE=1"
>"app_icon.rc" echo IDI_APP_ICON ICON "!ICON_RC!"

call :status "BUILD" "Compiling MiniLZO" "magenta"
cl /nologo /O2 /TC /I"%MINILZO_DIR%" /c "%MINILZO_DIR%\minilzo.c" /Fo"minilzo.obj" >>"%BUILD_LOG%" 2>&1 || exit /b 1

call :status "BUILD" "Compiling application and archive formats" "magenta"
cl /nologo /std:c++20 /O2 /EHsc /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"%SOURCE_DIR%" /I"%MINILZO_DIR%" /c "%SOURCE_DIR%\app\main.cpp" /Fo"main.obj" >>"%BUILD_LOG%" 2>&1 || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"%SOURCE_DIR%" /I"%MINILZO_DIR%" /c "%SOURCE_DIR%\formats\pc_ipak.cpp" /Fo"pc_ipak.obj" >>"%BUILD_LOG%" 2>&1 || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"%SOURCE_DIR%" /I"%MINILZO_DIR%" /c "%SOURCE_DIR%\formats\xbox_ipak.cpp" /Fo"xbox_ipak.obj" >>"%BUILD_LOG%" 2>&1 || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"%SOURCE_DIR%" /I"%MINILZO_DIR%" /c "%SOURCE_DIR%\formats\greenlight_ipak.cpp" /Fo"greenlight_ipak.obj" >>"%BUILD_LOG%" 2>&1 || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"%SOURCE_DIR%" /c "%SOURCE_DIR%\names\image_names.cpp" /Fo"image_names.obj" >>"%BUILD_LOG%" 2>&1 || exit /b 1

call :status "BUILD" "Linking iPak_Unpacker.exe" "magenta"
rc.exe /nologo /fo"app_icon.res" "app_icon.rc" >>"%BUILD_LOG%" 2>&1 || exit /b 1
link /nologo /OUT:"iPak_Unpacker.exe" "main.obj" "pc_ipak.obj" "xbox_ipak.obj" "greenlight_ipak.obj" "image_names.obj" "minilzo.obj" "app_icon.res" >>"%BUILD_LOG%" 2>&1 || exit /b 1
call :status "DONE" "Unified unpacker compiled successfully" "green"
popd
set "PUSHD_ACTIVE=0"
exit /b 0

:build_mingw
pushd "%OBJECT_DIR%" || exit /b 1
set "PUSHD_ACTIVE=1"
>"app_icon.rc" echo IDI_APP_ICON ICON "!ICON_RC!"

call :status "BUILD" "Compiling MiniLZO" "magenta"
gcc.exe -O2 -I"%MINILZO_DIR%" -c "%MINILZO_DIR%\minilzo.c" -o "minilzo.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1

call :status "BUILD" "Compiling application and archive formats" "magenta"
g++.exe -std=c++20 -O2 -Wall -Wextra -I"%SOURCE_DIR%" -I"%MINILZO_DIR%" -c "%SOURCE_DIR%\app\main.cpp" -o "main.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1
g++.exe -std=c++20 -O2 -Wall -Wextra -I"%SOURCE_DIR%" -I"%MINILZO_DIR%" -c "%SOURCE_DIR%\formats\pc_ipak.cpp" -o "pc_ipak.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1
g++.exe -std=c++20 -O2 -Wall -Wextra -I"%SOURCE_DIR%" -I"%MINILZO_DIR%" -c "%SOURCE_DIR%\formats\xbox_ipak.cpp" -o "xbox_ipak.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1
g++.exe -std=c++20 -O2 -Wall -Wextra -I"%SOURCE_DIR%" -I"%MINILZO_DIR%" -c "%SOURCE_DIR%\formats\greenlight_ipak.cpp" -o "greenlight_ipak.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1
g++.exe -std=c++20 -O2 -Wall -Wextra -I"%SOURCE_DIR%" -c "%SOURCE_DIR%\names\image_names.cpp" -o "image_names.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1

call :status "BUILD" "Linking iPak_Unpacker.exe" "magenta"
windres.exe -O coff "app_icon.rc" -o "app_icon.o" >>"%BUILD_LOG%" 2>&1 || exit /b 1
g++.exe -std=c++20 -O2 -municode "main.o" "pc_ipak.o" "xbox_ipak.o" "greenlight_ipak.o" "image_names.o" "minilzo.o" "app_icon.o" -o "iPak_Unpacker.exe" -static-libgcc -static-libstdc++ >>"%BUILD_LOG%" 2>&1 || exit /b 1
call :status "DONE" "Unified unpacker compiled successfully" "green"
popd
set "PUSHD_ACTIVE=0"
exit /b 0

:missing_compiler
call :status "ERROR" "No supported C/C++ compiler was found" "red"
set "PRINT_TEXT=  Install Visual Studio Build Tools with Desktop development with C++"
set "PRINT_COLOR=DarkGray"
call :print_color
set "PRINT_TEXT=  or install MinGW-w64 and add its bin folder to PATH."
set "PRINT_COLOR=DarkGray"
call :print_color
goto :failed

:compile_failed
call :status "ERROR" "Compilation or linking failed" "red"
if exist "%BUILD_LOG%" (
    echo.
    set "PRINT_TEXT=  Compiler output"
    set "PRINT_COLOR=Yellow"
    call :print_color
    set "PRINT_TEXT=  ----------------------------------------------------------------------"
    set "PRINT_COLOR=DarkGray"
    call :print_color
    type "%BUILD_LOG%"
    set "PRINT_TEXT=  ----------------------------------------------------------------------"
    set "PRINT_COLOR=DarkGray"
    call :print_color
)
goto :failed

:package_failed
call :status "ERROR" "The tool compiled, but packaging failed" "red"
goto :failed

:cleanup_failed
call :status "ERROR" "The temporary build folder could not be removed" "red"
goto :failed

:failed
if "%PUSHD_ACTIVE%"=="1" popd
echo.
call :status "FAILED" "The build did not complete" "red"
if exist "%BUILD_DIR%" call :status "LOG" "%BUILD_LOG%" "yellow"
echo.
set "PRINT_TEXT=Press Any Key to Close..."
set "PRINT_COLOR=White"
call :print_color
pause >nul
exit /b 1
