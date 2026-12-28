@echo off
rem Wrapper: build only, artifact lands in dist\GTwinkle-<version>.bin
powershell -NoProfile -ExecutionPolicy Bypass -Command "& '%~dp0build_ota.ps1'"
exit /b %ERRORLEVEL%
