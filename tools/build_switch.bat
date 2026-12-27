@echo off
rem Builds the Switch NRO: app\out\switch\renut.nro
rem Usage: tools\build_switch.bat [extra cmake --build args]
set "PATH=%LOCALAPPDATA%\Programs\Python\Python313;%USERPROFILE%\msys64\ucrt64\bin;C:\Program Files\CMake\bin;%LOCALAPPDATA%\Microsoft\WinGet\Links;%PATH%"
set "PY_FWD=%LOCALAPPDATA:\=/%/Programs/Python/Python313/python.exe"
set "DEVKITPRO=C:/devkitPro"
set "ROOT=%~dp0.."
if "%NVK_SDK%"=="" set "NVK_SDK=C:/devkitPro/mesa-switch-main-nfsmw-source/mesa-switch-main/mesa-unified-install/opt/devkitpro/portlibs/switch"
if "%BUILD_DIR%"=="" set "BUILD_DIR=%ROOT%\app\out\switch"
if "%JOBS%"=="" set "JOBS=10"
if not exist "%BUILD_DIR%\CMakeCache.txt" (
  cmake -S "%ROOT%\app" -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
    "-DCMAKE_TOOLCHAIN_FILE=%ROOT%\tools\switch\cmake\switch-devkitA64.cmake" ^
    "-DREXSDK_DIR=%ROOT%\sdk" "-DREXGLUE_SWITCH_NVK_SDK=%NVK_SDK%" ^
    -DPYTHON_EXECUTABLE=%PY_FWD% -DPython3_EXECUTABLE=%PY_FWD% %CMAKE_EXTRA% || exit /b 1
)
set "BANJO_IN_PLACE=%IN_PLACE%"
if "%BANJO_IN_PLACE%"=="" if /i "%GUARD_FORMS%"=="ON" set "BANJO_IN_PLACE=OFF"
set "BANJO_RECONFIGURE="
if not "%BANJO_IN_PLACE%"=="" findstr /x /i /c:"SASRT_HOT_IN_PLACE:BOOL=%BANJO_IN_PLACE%" "%BUILD_DIR%\CMakeCache.txt" >nul || set "BANJO_RECONFIGURE=-DSASRT_HOT_IN_PLACE=%BANJO_IN_PLACE%"
if not "%GUARD_FORMS%"=="" findstr /x /i /c:"SASRT_HOT_GUARD_FORMS:BOOL=%GUARD_FORMS%" "%BUILD_DIR%\CMakeCache.txt" >nul || set "BANJO_RECONFIGURE=%BANJO_RECONFIGURE% -DSASRT_HOT_GUARD_FORMS=%GUARD_FORMS%"
if not "%BANJO_RECONFIGURE%"=="" (
  cmake %BANJO_RECONFIGURE% "%BUILD_DIR%" || exit /b 1
)
cmake --build "%BUILD_DIR%" -j %JOBS% %*
