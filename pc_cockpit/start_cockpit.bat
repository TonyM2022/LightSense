@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo 正在启动 LightSense 智慧校园光健康驾驶舱 (http://127.0.0.1:8000) ...
start "" http://127.0.0.1:8000
python server.py --host 127.0.0.1 --port 8000
pause
