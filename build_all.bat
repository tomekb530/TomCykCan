@echo off
setlocal
echo ======================================================
echo    Budowanie obu projektow: ESP32-C6 + ESP32-S3
echo ======================================================
echo.

echo ------------------------------------------------------
echo [1/2] Budowanie ESP32-C6 (c6_bridge)...
echo ------------------------------------------------------
set IDF_TARGET=esp32c6
cd /d "%~dp0c6_bridge"
call idf.py build
if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [BLAD] Budowanie ESP32-C6 nie powiodlo sie!
    echo.
    pause
    exit /b %ERRORLEVEL%
)
echo [OK] ESP32-C6 zbudowany pomyslnie!
echo.

echo ------------------------------------------------------
echo [2/2] Budowanie ESP32-S3 (s3_gateway)...
echo ------------------------------------------------------
set IDF_TARGET=esp32s3
cd /d "%~dp0s3_gateway"
call idf.py build
if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [BLAD] Budowanie ESP32-S3 nie powiodlo sie!
    echo.
    pause
    exit /b %ERRORLEVEL%
)
echo [OK] ESP32-S3 zbudowany pomyslnie!
echo.

echo ======================================================
echo   [SUKCES] Oba projekty zostaly zbudowane pomyslnie!
echo ======================================================
echo.
pause
