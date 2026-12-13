@echo off
rem Install Waydroid (Android) into a distro. See waydroid\waydroid_install.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0waydroid\waydroid_install.ps1" %*
set RC=%ERRORLEVEL%
pause
exit /b %RC%
