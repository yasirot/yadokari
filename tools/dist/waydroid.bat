@echo off
rem Run Waydroid (Android). See waydroid\waydroid.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0waydroid\waydroid.ps1" %*
exit /b %ERRORLEVEL%
