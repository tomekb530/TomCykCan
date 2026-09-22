@echo off
setlocal
echo ======================================================
echo      Budowanie firmware dla ESP32-C6 (c6_bridge)
echo ======================================================
set IDF_TARGET=esp32c6
cd /d "%~dp0c6_bridge"

call idf.py build
if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [BLAD] Budowanie ESP32-C6 nie powiodlo sie!
    echo Upewnij sie, ze uruchamiasz ten plik w terminalu ESP-IDF.
    echo.
    pause
    exit /b %ERRORLEVEL%
)

echo.
echo ======================================================
echo   [OK] ESP32-C6 (c6_bridge) zbudowany pomyslnie!
echo ======================================================
echo.
pause
