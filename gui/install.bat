@echo off
setlocal
rem MicroMouse Timer GUI setup: installs Python 3 if it is missing, then the GUI's packages into gui\.venv.
rem Run it again any time; it only adds what is missing.
cd /d "%~dp0"

call :find
if not defined PY (
    echo Python 3 with tkinter was not found. Installing Python 3.12 with winget...
    where winget >nul 2>nul || goto :nowinget
    winget install -e --id Python.Python.3.12 --scope user --accept-package-agreements --accept-source-agreements
    call :find
)
if not defined PY goto :nopython
echo Using Python: %PY%

rem A venv whose Python was removed or moved is rebuilt.
if exist ".venv\Scripts\python.exe" (
    ".venv\Scripts\python.exe" -c "import tkinter" >nul 2>nul || rmdir /s /q .venv
)
if not exist ".venv\Scripts\python.exe" (
    echo Creating .venv ...
    %PY% -m venv .venv || goto :fail
)
".venv\Scripts\python.exe" -m pip install --upgrade pip --disable-pip-version-check -q
".venv\Scripts\python.exe" -m pip install -r requirements.txt --disable-pip-version-check || goto :fail

echo.
echo Done. Start the GUI with run_gui.bat  (or: run_gui.bat --demo  without hardware)
goto :end

rem ---- sets PY to a Python 3 that has tkinter, or leaves it empty
:find
set "PY="
py -3 -c "import tkinter" >nul 2>nul && (set "PY=py -3" & exit /b 0)
python -c "import tkinter" >nul 2>nul && (set "PY=python" & exit /b 0)
rem Just installed by winget: not on this window's PATH yet
for /d %%D in ("%LOCALAPPDATA%\Programs\Python\Python3*") do (
    if exist "%%D\python.exe" "%%D\python.exe" -c "import tkinter" >nul 2>nul && set PY="%%D\python.exe"
)
exit /b 0

:nowinget
echo winget is not available. Install Python 3 from https://www.python.org/downloads/
echo (tick "Add python.exe to PATH"), then run this file again.
goto :end

:nopython
echo Python was installed but could not be found. Close this window and run install.bat again.
goto :end

:fail
echo.
echo Setup failed, see the messages above.

:end
if /i not "%~1"=="nopause" pause
