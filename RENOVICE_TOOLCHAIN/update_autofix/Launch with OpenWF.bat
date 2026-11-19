@echo off
cd /d "%~dp0"
rem Re-applies the bootstrapper exe patch after a Steam update (see OpenWF\Fix After Update.ps1)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0OpenWF\Fix After Update.ps1"
start "" Warframe.x64.exe
