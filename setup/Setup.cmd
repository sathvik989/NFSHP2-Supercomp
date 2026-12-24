@echo off
rem Starts the setup on Windows: runs port_setup.py with the Python launcher (py -3) or python.
cd /d "%~dp0"
where py >nul 2>nul
if %errorlevel%==0 (
    py -3 port_setup.py %*
) else (
    where python >nul 2>nul
    if errorlevel 1 (
        echo Python 3.10 or newer is needed: install it from python.org ^(it includes Tkinter^).
    ) else (
        python port_setup.py %*
    )
)
if errorlevel 1 pause
