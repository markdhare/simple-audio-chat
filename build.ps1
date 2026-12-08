# Build script for simple-audio-chat (Windows single standalone .exe)
# Requires MinGW-w64 g++ and windres on PATH (no admin required)
$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path build | Out-Null

Write-Host "[1/3] Compiling Windows resources (manifest + version info)..." -ForegroundColor Cyan
windres src/resource.rc -O coff -o build/resource.o
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[2/3] Building simple-audio-chat.exe (statically linked, single-file GUI)..." -ForegroundColor Cyan
g++ -std=c++20 -Os -s -Wall -Wextra `
    -DUNICODE -D_UNICODE `
    src/fec.cpp src/protocol.cpp src/modem.cpp src/audio_wasapi.cpp src/config.cpp src/main_gui.cpp `
    build/resource.o `
    -static -mwindows -municode `
    -lcomctl32 -lole32 -luuid -lavrt -lshell32 -lgdi32 -luser32 -luxtheme `
    -o simple-audio-chat.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$sizeKB = [math]::Round((Get-Item simple-audio-chat.exe).Length / 1KB, 1)
Write-Host "Built simple-audio-chat.exe ($sizeKB KB)" -ForegroundColor Green

Write-Host "[3/3] Building and running DSP/FEC simulation tests..." -ForegroundColor Cyan
g++ -std=c++20 -O2 -Wall -Wextra `
    src/fec.cpp src/protocol.cpp src/modem.cpp tests/modem_tests.cpp `
    -o build/modem_tests.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

.\build\modem_tests.exe
exit $LASTEXITCODE
