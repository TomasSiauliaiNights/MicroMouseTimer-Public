@echo off
rem Starts the MicroMouse Timer GUI (runs install.bat first if needed). Extra arguments go to the GUI, e.g. run_gui.bat --demo
cd /d "%~dp0"
if not exist ".venv\Scripts\pythonw.exe" call install.bat nopause
if not exist ".venv\Scripts\pythonw.exe" (
    pause
    exit /b 1
)
start "" ".venv\Scripts\pythonw.exe" microtimer_gui.py %*
