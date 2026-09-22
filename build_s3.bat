@echo off
setlocal
echo ======================================================
echo      Budowanie firmware dla ESP32-S3 (s3_gateway)
echo ======================================================
set IDF_TARGET=esp32s3
cd /d "%~dp0s3_gateway"

call idf.py build
if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [BLAD] Budowanie ESP32-S3 nie powiodlo sie!
    echo Upewnij sie, ze uruchamiasz ten plik w terminalu ESP-IDF.
    echo.
    pause
    exit /b %ERRORLEVEL%
)

echo.
echo ======================================================
echo   [OK] ESP32-S3 (s3_gateway) zbudowany pomyslnie!
echo ======================================================
echo.
pause
