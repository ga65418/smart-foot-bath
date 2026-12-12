@echo off
chcp 65001 >nul
cd /d "%~dp0"

set "NODE=node"
where node >nul 2>nul
if errorlevel 1 (
  set "NODE=C:\Users\高\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\node\bin\node.exe"
)

if not exist "%NODE%" (
  echo 找不到 Node.js，请先安装或修改本脚本里的 NODE 路径。
  pause
  exit /b 1
)

"%NODE%" server.js
if errorlevel 1 pause
