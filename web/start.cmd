@echo off
setlocal
cd /d "%~dp0"
if "%~1"=="" if not defined DEVICE_WS if not defined ESP32_VOICE_WS (
    set /p "DEVICE_WS=Device WebSocket URL (ws://DEVICE-IP:8080/ws): "
)
python -X utf8 server.py %*
