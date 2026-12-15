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
cd /d "%~dp0"
if not exist build mkdir build
if not exist build\zxing.lib call third_party\build_zxing.bat || exit /b 1
rc /nologo /fo build\zipshot.res res\zipshot.rc || exit /b 1
cl /nologo /O2 /GL /GS /guard:cf /Gy /W3 /EHsc /std:c++20 /Zc:__cplusplus /utf-8 /MT /DUNICODE /D_UNICODE /Ithird_party\zxing-cpp\core\src ^
   src\app.cpp src\capture.cpp src\output.cpp src\png_encode_fast.cpp third_party\fpng\fpng.cpp src\overlay.cpp src\editor.cpp src\toast.cpp src\recorder.cpp src\mainwindow.cpp src\clipboard_shelf.cpp src\cursor_video.cpp src\i18n.cpp src\sharex_import.cpp src\colorpicker.cpp src\combine.cpp src\imageops.cpp src\imagedialogs.cpp src\shapes_ext.cpp src\stickers.cpp src\updater.cpp src\wasapi_audio.cpp src\gpu_recorder.cpp src\video_editor.cpp src\settings_dialog.cpp src\tools.cpp ^
   third_party\qrcodegen\qrcodegen.c ^
   build\zipshot.res build\zxing.lib /Fobuild\ /Fe:build\zipshot.exe ^
   /link /LTCG /OPT:REF /OPT:ICF /DYNAMICBASE /NXCOMPAT /guard:cf /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\zipshot.manifest ^
   user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib windowscodecs.lib d2d1.lib dwrite.lib ^
   dwmapi.lib winmm.lib dxgi.lib d3d11.lib msimg32.lib advapi32.lib comdlg32.lib winhttp.lib mfplat.lib mfreadwrite.lib mfuuid.lib bcrypt.lib runtimeobject.lib
