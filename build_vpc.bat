@echo off
setlocal

set "ROOT=%~dp0"
set "VPC_PROJ=%ROOT%external\vpc\utils\vpc\vpc.vcxproj"
set "VPC_OUT=%ROOT%devtools\bin\vpc.exe"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo ERROR: vswhere.exe not found. Please install Visual Studio with the Desktop C++ workload.
    exit /b 1
)

set "MSBUILD="
for /f "usebackq tokens=*" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do (
    if not defined MSBUILD set "MSBUILD=%%I"
)

if not defined MSBUILD (
    echo ERROR: Could not locate MSBuild.exe via vswhere.
    exit /b 1
)

echo Building VPC...
"%MSBUILD%" "%VPC_PROJ%" /p:Configuration=Release /p:Platform=Win32 /m /nologo /v:minimal
if errorlevel 1 (
    echo ERROR: Failed to build VPC.
    exit /b 1
)

if not exist "%VPC_OUT%" (
    if not exist "%ROOT%devtools\bin" mkdir "%ROOT%devtools\bin"
    if exist "%ROOT%external\vpc\utils\vpc\Release\vpc.exe" (
        copy /y "%ROOT%external\vpc\utils\vpc\Release\vpc.exe" "%VPC_OUT%" >nul
    )
    if exist "%ROOT%external\vpc\utils\vpc\Release\vpc.pdb" (
        copy /y "%ROOT%external\vpc\utils\vpc\Release\vpc.pdb" "%ROOT%devtools\bin\vpc.pdb" >nul
    )
)

if not exist "%VPC_OUT%" (
    echo ERROR: VPC build succeeded but "%VPC_OUT%" was not produced.
    exit /b 1
)

exit /b 0
