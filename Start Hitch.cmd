@echo off
cd /d "%~dp0"
".venv\Scripts\python.exe" hitch.py
if errorlevel 1 pause
