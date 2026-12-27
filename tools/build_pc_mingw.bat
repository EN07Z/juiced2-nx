@echo off
rem juiced2-nx: PC build with MSYS2 UCRT64 clang/clang++ (Vulkan backend).
rem Usage: tools\build_pc_mingw.bat [extra cmake --build args]
rem   BUILD_DIR (env) defaults to app\out\pc; RENUT (env) = ON builds Renut's renderer in (default ON).
setlocal
set "ROOT=%~dp0.."
set "MSYS=%USERPROFILE%\msys64\ucrt64\bin"
set "MSYS_FWD=%MSYS:\=/%"
set "PY_FWD=%LOCALAPPDATA:\=/%/Programs/Python/Python313/python.exe"
set "PATH=%MSYS%;%LOCALAPPDATA%\Programs\Python\Python313;C:\Program Files\CMake\bin;%LOCALAPPDATA%\Microsoft\WinGet\Links;%PATH%"
if "%BUILD_DIR%"=="" set "BUILD_DIR=%ROOT%\app\out\pc"
if "%REXSDK_DIR%"=="" set "REXSDK_DIR=%ROOT%\sdk"
if "%RENUT%"=="" set "RENUT=ON"
if not exist "%ROOT%\app\generated\rexglue.cmake" (
  echo build_pc_mingw: no app\generated\rexglue.cmake: run tools\codegen.ps1 and post_codegen.py first
  exit /b 1
)
if not exist "%BUILD_DIR%\CMakeCache.txt" (
  cmake -S "%ROOT%\app" -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_C_COMPILER="%MSYS_FWD%/clang.exe" -DCMAKE_CXX_COMPILER="%MSYS_FWD%/clang++.exe" ^
    "-DCMAKE_C_FLAGS=-march=x86-64-v2 -isystem %ROOT%\app\thirdparty\dx12_headers -isystem %USERPROFILE:\=/%/msys64/ucrt64/include/dxguids" ^
    "-DCMAKE_CXX_FLAGS=-march=x86-64-v2 -isystem %ROOT%\app\thirdparty\dx12_headers -isystem %USERPROFILE:\=/%/msys64/ucrt64/include/dxguids" ^
    -DREXGLUE_USE_D3D12=OFF -DREXGLUE_USE_VULKAN=ON -DREXGLUE_ENABLE_TRACY=OFF ^
    -DPYTHON_EXECUTABLE=%PY_FWD% -DPython3_EXECUTABLE=%PY_FWD% ^
    "-DREXSDK_DIR=%REXSDK_DIR%" -DBANJO_RENUT_RENDERER=%RENUT% %CMAKE_EXTRA% || exit /b 1
)
cmake --build "%BUILD_DIR%" -j 14 %* || exit /b 1
for %%D in (libgcc_s_seh-1.dll libwinpthread-1.dll libstdc++-6.dll libopus-0.dll) do (
  if exist "%MSYS%\%%D" copy /y "%MSYS%\%%D" "%BUILD_DIR%\%%D" >nul
)
if not exist "%BUILD_DIR%\libopus-0.dll" if exist "C:\Program Files\Shotcut\libopus-0.dll" (
  copy /y "C:\Program Files\Shotcut\libopus-0.dll" "%BUILD_DIR%\libopus-0.dll" >nul
)
