@echo off
setlocal enabledelayedexpansion
echo ======================================================
echo    Budowanie i Wgrywanie ESP32-S3 (s3_gateway)
echo ======================================================
echo.

set PORT=%1
if "%PORT%"=="" set PORT=COM18

REM Sprawdz czy idf.py jest dostepne, jesli nie - sprobuj zaladowac srodowisko ESP-IDF
where idf.py >nul 2>nul
if %ERRORLEVEL% NEQ 0 (
    if exist "C:\esp\v6.0.1\esp-idf\export.bat" (
        echo Ladowanie srodowiska ESP-IDF (C:\esp\v6.0.1\esp-idf)...
        call "C:\esp\v6.0.1\esp-idf\export.bat"
    ) else if exist "C:\esp\v6.0.2\esp-idf\export.bat" (
        echo Ladowanie srodowiska ESP-IDF (C:\esp\v6.0.2\esp-idf)...
        call "C:\esp\v6.0.2\esp-idf\export.bat"
    ) else if exist "%IDF_PATH%\export.bat" (
        echo Ladowanie srodowiska ESP-IDF z IDF_PATH...
        call "%IDF_PATH%\export.bat"
    ) else (
        echo [OSTRZEZENIE] Nie znaleziono srodowiska ESP-IDF. Uruchom ten skrypt w 'ESP-IDF Command Prompt'.
    )
)

set IDF_TARGET=esp32s3
cd /d "%~dp0s3_gateway"

echo.
echo Kompilowanie i wgrywanie na port %PORT%...
call idf.py -p %PORT% flash monitor
if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [BLAD] Wgrywanie nie powiodlo sie!
    echo Sprawdz czy podales prawidlowy port COM (np. flash_s3.bat COM18).
    pause
    exit /b %ERRORLEVEL%
)

pause
