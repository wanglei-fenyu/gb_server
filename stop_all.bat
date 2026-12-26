@echo off
:: stop_all.bat - stop the full server set
:: Windows console apps cannot be signaled by taskkill without /F ("only forcibly
:: terminate is possible"), so /F is used here. For graceful shutdown press Ctrl+C
:: in each server window; on Linux use ./stop_all.sh (start_all.sh forwards SIGTERM).
taskkill /F /IM db_server.exe /IM game_server.exe /IM scene_server.exe /IM gateway_server.exe /IM login-server.exe /IM mail-server.exe /IM chat-server.exe
exit /b 0
