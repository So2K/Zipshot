@echo off
setlocal
if defined VCToolsInstallDir goto toolchain_ready
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "ZIPSHOT_VS=%%i"
if not defined ZIPSHOT_VS (
    echo Visual Studio C++ build tools were not found.
    exit /b 1
)
call "%ZIPSHOT_VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:toolchain_ready
cd /d "%~dp0\.."
if not exist build\tests mkdir build\tests
cl /nologo /O2 /W3 /EHsc /std:c++20 /utf-8 /MT /DUNICODE /D_UNICODE ^
   tests\tools_tests.cpp src\tools.cpp ^
   third_party\quirc\quirc.c third_party\quirc\decode.c third_party\quirc\identify.c third_party\quirc\version_db.c third_party\qrcodegen\qrcodegen.c ^
   /Fobuild\tests\ /Fe:build\tests\tools_tests.exe ^
   /link user32.lib gdi32.lib shell32.lib comdlg32.lib dwmapi.lib bcrypt.lib runtimeobject.lib || exit /b 1
build\tests\tools_tests.exe
exit /b %errorlevel%
