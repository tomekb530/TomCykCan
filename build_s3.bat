@echo off
setlocal
echo ======================================================
echo      Budowanie firmware dla ESP32-S3 (s3_gateway)
echo ======================================================
where idf.py >nul 2>nul
if %ERRORLEVEL% NEQ 0 (
    if exist "C:\Espressif\frameworks\esp-idf-v5.3\export.bat" (
        call "C:\Espressif\frameworks\esp-idf-v5.3\export.bat"
    ) else if exist "C:\Espressif\frameworks\esp-idf-v5.4\export.bat" (
        call "C:\Espressif\frameworks\esp-idf-v5.4\export.bat"
    ) else if exist "C:\Espressif\frameworks\esp-idf-v5.2\export.bat" (
        call "C:\Espressif\frameworks\esp-idf-v5.2\export.bat"
    ) else if exist "C:\Espressif\frameworks\esp-idf-v5.1\export.bat" (
        call "C:\Espressif\frameworks\esp-idf-v5.1\export.bat"
    ) else if exist "C:\esp\v6.0.1\esp-idf\export.bat" (
        call "C:\esp\v6.0.1\esp-idf\export.bat"
    ) else if exist "C:\esp\v6.0.2\esp-idf\export.bat" (
        call "C:\esp\v6.0.2\esp-idf\export.bat"
    ) else if exist "C:\esp\esp-idf\export.bat" (
        call "C:\esp\esp-idf\export.bat"
    ) else if exist "%IDF_PATH%\export.bat" (
        call "%IDF_PATH%\export.bat"
    )
)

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
