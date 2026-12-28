@echo off
rem Builds the server if needed, starts a simulated market and opens the dashboard.
rem Extra arguments go to the server.
setlocal
cd /d "%~dp0.."

cmake -B build -DCMAKE_BUILD_TYPE=Release -DEXCH_BUILD_TESTS=OFF || goto :failed
cmake --build build --config Release --parallel --target exchange_server || goto :failed

set "SERVER=build\Release\exchange_server.exe"
if not exist "%SERVER%" set "SERVER=build\exchange_server.exe"

set "PORT=8080"
set "PREVIOUS="
for %%a in (%*) do call :find_port %%a

start "" /b cmd /c "timeout /t 2 /nobreak >nul & start http://127.0.0.1:%PORT%"
"%SERVER%" --demo %*
exit /b %errorlevel%

:find_port
if "%PREVIOUS%"=="--port" set "PORT=%~1"
set "PREVIOUS=%~1"
exit /b 0

:failed
echo Build failed. You need CMake 3.16 or later, Git and Visual Studio 2022 with the C++ workload.
exit /b 1
