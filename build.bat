@echo off
REM Builds FrameLock (64-bit and 32-bit) with Visual Studio 2022 + CMake, runs the unit tests and fills .\dist.
REM Requirements: Visual Studio 2022 with "Desktop development with C++" (includes CMake and the Windows SDK),
REM and internet access on the first configure (MinHook and Vulkan-Headers are downloaded).
setlocal
cd /d "%~dp0"
REM Find CMake: use the one on PATH, otherwise the one bundled with the latest Visual Studio.
where cmake >nul 2>nul && goto :havecmake
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :novs
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH goto :novs
call "%VSPATH%\Common7\Tools\VsDevCmd.bat" -arch=amd64 >nul
where cmake >nul 2>nul || goto :novs
:havecmake

cmake --preset x64 || goto :err
cmake --build --preset x64-release || goto :err
ctest --preset x64-release || goto :err
cmake --preset x86 || goto :err
cmake --build --preset x86-release || goto :err
ctest --preset x86-release || goto :err

if not exist dist mkdir dist
copy /y build64\Release\FrameLock64.exe dist\ >nul || goto :err
copy /y build64\Release\FrameLockHook64.dll dist\ >nul || goto :err
copy /y build32\Release\FrameLock32.exe dist\ >nul || goto :err
copy /y build32\Release\FrameLockHook32.dll dist\ >nul || goto :err
copy /y README.md dist\ >nul
copy /y CHANGELOG.md dist\ >nul
echo.
echo ==== Done. The program is in the "dist" folder. Run FrameLock64.exe for 64-bit games. ====
pause
exit /b 0
:novs
echo CMake / Visual Studio 2022 was not found. Install Visual Studio 2022 with "Desktop development with C++".
pause
exit /b 1
:err
echo BUILD FAILED
pause
exit /b 1
