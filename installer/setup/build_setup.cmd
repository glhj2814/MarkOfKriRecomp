@echo off
rem Builds MokSetup.exe. Run in an "x64 Native Tools Command Prompt for VS":
rem   build_setup.cmd <output folder> [<build folder of the launcher>]
rem It is a target of the launcher's build, because it is made of the launcher's parts. Configure that one first
rem (README.md); without the second argument it is the folder "launcher" beside the output folder.
setlocal
if "%~1"=="" (echo usage: build_setup.cmd ^<output folder^> [^<build folder of the launcher^>] & exit /b 2)
set "from=%~2"
if "%from%"=="" set "from=%~1\..\launcher"
if not exist "%from%\CMakeCache.txt" (echo %from% is not a configured build folder of the launcher & exit /b 1)
cmake --build "%from%" --config Release --target MokSetup -- /m:2 /v:m /nologo || exit /b 1
if not exist "%~1" mkdir "%~1"
copy /y "%from%\Release\MokSetup.exe" "%~1\MokSetup.exe" >nul
