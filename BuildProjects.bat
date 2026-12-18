@echo off
setlocal

premake5.exe --os=windows vs2022
if errorlevel 1 exit /b %errorlevel%

msbuild projects\windows\gmsv_binarytable_32.vcxproj /p:Configuration=Release /p:Platform=Win32
if errorlevel 1 exit /b %errorlevel%

msbuild projects\windows\gmsv_binarytable_64.vcxproj /p:Configuration=Release /p:Platform=x64
if errorlevel 1 exit /b %errorlevel%

echo Built Windows x86 and x64 modules in build\
