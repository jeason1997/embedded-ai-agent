@echo off
setlocal
cd /d "%~dp0"
if "%~1"=="" if not defined DEVICE_WS if not defined ESP32_VOICE_WS (
    set /p "DEVICE_WS=Device IP (e.g. 192.168.1.50): "
)
python -X utf8 server.py %*
