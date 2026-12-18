@echo off
rem Builds the settings app twice with the C# compiler that ships with Windows (.NET Framework 4):
rem   build\Disgaea5-Reforged_config.exe         every setting
rem   build\Disgaea5-Reforged_config_simple.exe  without the Advanced tab and the developer hotkeys
setlocal
cd /d "%~dp0"
if not exist ..\..\build mkdir ..\..\build
rem (a Visual Studio build passes its own LIB paths, which csc warns about)
set LIB=
set CSC="%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /target:winexe /optimize+ /r:System.Windows.Forms.dll /r:System.Drawing.dll
%CSC% /out:..\..\build\Disgaea5-Reforged_config.exe Disgaea5ReforgedConfig.cs Settings.cs
if errorlevel 1 ( echo BUILD FAILED & exit /b 1 )
%CSC% /define:SIMPLE /out:..\..\build\Disgaea5-Reforged_config_simple.exe Disgaea5ReforgedConfig.cs Settings.cs
if errorlevel 1 ( echo BUILD FAILED & exit /b 1 )
echo BUILD OK: build\Disgaea5-Reforged_config.exe, build\Disgaea5-Reforged_config_simple.exe
endlocal
