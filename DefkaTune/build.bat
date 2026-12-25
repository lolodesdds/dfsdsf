@echo off
cd /d "%~dp0"
cmake -S . -B build -A x64 || goto :err
cmake --build build --config Release --parallel || goto :err
echo.
echo DONE: build\DefkaTune_artefacts\Release\VST3
pause
exit /b 0
:err
echo BUILD FAILED
pause
