@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set OUT=%~dp0out
if not exist "%OUT%" mkdir "%OUT%"
cd /d "%OUT%" || exit /b 2
cl /nologo /EHsc /O2 /guard:cf /std:c++17 /LD "%~dp0VgeBedrockHost.cpp" user32.lib bcrypt.lib /Fe:vge_bedrock.dll /link /GUARD:CF /CETCOMPAT /HIGHENTROPYVA || exit /b 3
cl /nologo /EHsc /O2 /guard:cf /std:c++17 "%~dp0sample\sample.cpp" vge_bedrock.lib user32.lib /Fe:bedrock_sample.exe /link /GUARD:CF /CETCOMPAT /HIGHENTROPYVA || exit /b 4
copy /y "%~dp0sample\embed-a.html" "%OUT%" >nul
copy /y "%~dp0sample\embed-b.html" "%OUT%" >nul
exit /b 0
