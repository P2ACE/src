@echo off
setlocal
cd /d "%~dp0"

call "%~dp0build_vpc.bat"
if errorlevel 1 (
    pause
    exit /b 1
)

echo Building Win32 solution...
devtools\bin\vpc.exe /2026 /portal2 /nop4add /NO_CEG +game /mksln portal2.slnx
pause
