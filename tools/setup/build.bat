@echo off
rem Builds the players' setup (the front end of a release) with the C# compiler that ships with Windows (.NET
rem Framework 4): build\Disgaea5-Reforged-Setup.exe. tools\release\package.ps1 calls it with the mod's version.
rem   build.bat [version]
setlocal
cd /d "%~dp0"
if not exist ..\..\build mkdir ..\..\build
set VER=%~1
if "%VER%"=="" set VER=0.0.0
set INFO=..\..\build\setup_version.cs
> %INFO% echo [assembly: System.Reflection.AssemblyTitle("Disgaea 5 Reforged Setup")]
>> %INFO% echo [assembly: System.Reflection.AssemblyProduct("Disgaea 5 Reforged Setup")]
>> %INFO% echo [assembly: System.Reflection.AssemblyVersion("%VER%.0")]
>> %INFO% echo [assembly: System.Reflection.AssemblyFileVersion("%VER%.0")]
>> %INFO% echo [assembly: System.Reflection.AssemblyInformationalVersion("%VER%")]
rem (a Visual Studio build passes its own LIB paths, which csc warns about)
set LIB=
"%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /target:winexe /optimize+ /r:System.Windows.Forms.dll /r:System.Drawing.dll /out:..\..\build\Disgaea5-Reforged-Setup.exe Disgaea5ReforgedSetup.cs %INFO%
if errorlevel 1 ( echo BUILD FAILED & exit /b 1 )
echo BUILD OK: build\Disgaea5-Reforged-Setup.exe
endlocal
