@echo off
setlocal
if defined VCToolsInstallDir goto toolchain_ready
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "ZIPSHOT_VS=%%i"
if not defined ZIPSHOT_VS exit /b 1
call "%ZIPSHOT_VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:toolchain_ready
cd /d "%~dp0\.."
if not exist build\zxing mkdir build\zxing
set "Z=third_party\zxing-cpp\core\src"
cl /nologo /c /O2 /MP /GS /guard:cf /Gy /W0 /EHsc /std:c++20 /Zc:__cplusplus /utf-8 /MT ^
   /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DZXING_READERS /I%Z% /Fobuild\zxing\ ^
   %Z%\libzueci\zueci.c ^
   %Z%\Barcode.cpp %Z%\BarcodeFormat.cpp %Z%\BitArray.cpp %Z%\BitMatrix.cpp %Z%\BitMatrixIO.cpp ^
   %Z%\BitSource.cpp %Z%\BinaryBitmap.cpp %Z%\CharacterSet.cpp %Z%\ConcentricFinder.cpp %Z%\Content.cpp ^
   %Z%\ECI.cpp %Z%\Error.cpp %Z%\GenericGF.cpp %Z%\GenericGFPoly.cpp %Z%\GlobalHistogramBinarizer.cpp ^
   %Z%\GridSampler.cpp %Z%\GTIN.cpp %Z%\HRI.cpp %Z%\HybridBinarizer.cpp %Z%\MultiFormatReader.cpp ^
   %Z%\PerspectiveTransform.cpp %Z%\ReadBarcode.cpp %Z%\ReedSolomonDecoder.cpp %Z%\ResultPoint.cpp ^
   %Z%\TextDecoder.cpp %Z%\TextUtfEncoding.cpp %Z%\Utf.cpp %Z%\WhiteRectDetector.cpp %Z%\ZXingCpp.cpp ^
   %Z%\qrcode\QRBitMatrixParser.cpp %Z%\qrcode\QRCodecMode.cpp %Z%\qrcode\QRDataBlock.cpp ^
   %Z%\qrcode\QRDecoder.cpp %Z%\qrcode\QRDetector.cpp %Z%\qrcode\QRErrorCorrectionLevel.cpp ^
   %Z%\qrcode\QRFormatInformation.cpp %Z%\qrcode\QRReader.cpp %Z%\qrcode\QRVersion.cpp ^
   %Z%\datamatrix\DMBitLayout.cpp %Z%\datamatrix\DMDataBlock.cpp %Z%\datamatrix\DMDecoder.cpp ^
   %Z%\datamatrix\DMDetector.cpp %Z%\datamatrix\DMReader.cpp %Z%\datamatrix\DMVersion.cpp ^
   %Z%\aztec\AZDecoder.cpp %Z%\aztec\AZDetector.cpp %Z%\aztec\AZReader.cpp ^
   %Z%\pdf417\PDFBarcodeValue.cpp %Z%\pdf417\PDFBoundingBox.cpp %Z%\pdf417\PDFCodewordDecoder.cpp %Z%\pdf417\PDFDecoder.cpp ^
   %Z%\pdf417\PDFDetectionResult.cpp %Z%\pdf417\PDFDetectionResultColumn.cpp %Z%\pdf417\PDFDetector.cpp ^
   %Z%\pdf417\PDFModulusGF.cpp %Z%\pdf417\PDFModulusPoly.cpp %Z%\pdf417\PDFReader.cpp %Z%\pdf417\PDFScanningDecoder.cpp %Z%\pdf417\ZXBigInteger.cpp ^
   %Z%\maxicode\MCBitMatrixParser.cpp %Z%\maxicode\MCDecoder.cpp %Z%\maxicode\MCReader.cpp ^
   %Z%\oned\ODCodabarReader.cpp %Z%\oned\ODCode39Reader.cpp %Z%\oned\ODCode93Reader.cpp ^
   %Z%\oned\ODCode128Patterns.cpp %Z%\oned\ODCode128Reader.cpp %Z%\oned\ODDataBarCommon.cpp ^
   %Z%\oned\ODDataBarExpandedBitDecoder.cpp %Z%\oned\ODDataBarExpandedReader.cpp %Z%\oned\ODDataBarLimitedReader.cpp ^
   %Z%\oned\ODDataBarReader.cpp %Z%\oned\ODDXFilmEdgeReader.cpp %Z%\oned\ODITFReader.cpp ^
   %Z%\oned\ODMultiUPCEANReader.cpp %Z%\oned\ODReader.cpp %Z%\oned\ODUPCEANCommon.cpp || exit /b 1
lib /nologo /OUT:build\zxing.lib build\zxing\*.obj || exit /b 1
exit /b 0
