@echo off
setlocal
cd /d "%~dp0"

where node >nul 2>nul
if errorlevel 1 (
    echo Node.js is required. Install Node.js 18 or newer from https://nodejs.org/
    pause
    exit /b 1
)

node -e "if (Number(process.versions.node.split('.')[0]) < 18) process.exit(1)"
if errorlevel 1 (
    echo Node.js 18 or newer is required. Detected version:
    node --version
    pause
    exit /b 1
)

for %%F in (web\index.html web\dist\emu.js web\dist\emu.wasm web\manifest.json tools\web-server.mjs) do (
    if not exist "%%F" (
        echo Required emulator file is missing: %%F
        echo Make sure this is a complete repository checkout.
        pause
        exit /b 1
    )
)

if not defined PORT set "PORT=8080"
echo Starting the genuine iPhone OS 1.0 emulator server on Windows...
echo Open http://localhost:%PORT%/ in your browser. Press Ctrl+C to stop.
node tools\web-server.mjs
set "SERVER_EXIT=%ERRORLEVEL%"
if not "%SERVER_EXIT%"=="0" (
    echo The emulator server stopped with exit code %SERVER_EXIT%.
    pause
)
exit /b %SERVER_EXIT%
