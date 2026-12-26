: <<'WINE_BATCH'
@echo off
rem Linux: sh Streamlined_fetcher_windows.bat
rem Wine: use the same shell code through the default Z: drive.
reg query "HKCU\Software\Wine" >nul 2>nul
if not errorlevel 1 goto :WINE_MENU
if exist "Z:\bin\sh" if exist "Z:\etc\os-release" goto :WINE_MENU
@echo off
setlocal enabledelayedexpansion

REM Config
set "REPO=NVIDIA-RTX/Streamline"
set "DEST=%~dp0streamline"
set "WORKDIR=%TEMP%\streamline_dl_%RANDOM%"
set "ZIPFILE=%WORKDIR%\release.zip"
set "EXTRACTDIR=%WORKDIR%\extracted"

echo ==========================
echo  Streamline files fetcher
echo ==========================
echo v1.1
echo.
echo.
echo [1] Download latest Streamline DLLs
echo.
echo [2] Delete "streamline" folder
echo.
choice /c 12 /n /m "Select an option (1 or 2): "
echo.

if errorlevel 2 goto :removal
if errorlevel 1 goto :downloader

:removal
echo.
if exist "%DEST%" (
    echo Deleting "streamline" folder and all its contents...
    rmdir /s /q "%DEST%"
    echo Done.
) else (
    echo Folder "streamline" does not exist. Nothing to delete.
)
echo.
pause
exit /b 0

:downloader

mkdir "%WORKDIR%" 2>nul
mkdir "%EXTRACTDIR%" 2>nul
if not exist "%DEST%" mkdir "%DEST%"

REM Locate the latest ZIP release
echo --- Looking up latest release info ---
echo.
powershell -NoProfile -Command ^
    "$ErrorActionPreference='Stop';" ^
    "$r = Invoke-RestMethod -Uri 'https://api.github.com/repos/%REPO%/releases/latest' -Headers @{ 'User-Agent' = 'batch-script' };" ^
    "$asset = $r.assets | Where-Object { $_.name -match '^streamline-sdk-v[0-9.]+\.zip$' } | Select-Object -First 1;" ^
    "if (-not $asset) { Write-Error 'No .zip asset found in latest release.'; exit 1 }" ^
    "$asset.browser_download_url | Out-File -Encoding ascii '%WORKDIR%\asset_url.txt';" ^
    "$asset.name | Out-File -Encoding ascii '%WORKDIR%\asset_name.txt';" ^
    "Write-Host ('Found asset: ' + $asset.name)"

if not exist "%WORKDIR%\asset_url.txt" (
    echo ERROR: Could not determine the latest release asset URL.
    goto :cleanup_fail
)

set /p ASSET_URL=<"%WORKDIR%\asset_url.txt"
set /p ASSET_NAME=<"%WORKDIR%\asset_name.txt"

if "%ASSET_URL%"=="" (
    echo ERROR: Asset URL was empty.
    goto :cleanup_fail
)

echo.
echo Download URL: %ASSET_URL%
echo.

REM Download the ZIP
echo --- Downloading %ASSET_NAME% ---
echo.
curl -L --fail -o "%ZIPFILE%" "%ASSET_URL%"
if errorlevel 1 (
    echo ERROR: Download failed.
    goto :cleanup_fail
)
echo.

REM ZIP extraction
echo --- Extracting archive ---
powershell -NoProfile -Command "Expand-Archive -LiteralPath '%ZIPFILE%' -DestinationPath '%EXTRACTDIR%' -Force"
if errorlevel 1 (
    echo ERROR: Extraction failed.
    goto :cleanup_fail
)
echo.

REM Locate DLL files and transfer to folder
echo --- Searching for bin\x64 folders and copying .dll files ---
set FOUND=0
for /f "delims=" %%D in ('dir /ad /b /s "%EXTRACTDIR%" ^| findstr /i "\\bin\\x64$"') do (
    set FOUND=1
    echo   Found: %%D
    xcopy "%%D\*.dll" "%DEST%\" /Y /Q >nul
)

if "%FOUND%"=="0" (
    echo WARNING: No bin\x64 folder was found inside the archive.
    echo The archive layout may have changed - check "%EXTRACTDIR%" manually.
    goto :cleanup_fail
)

echo.
echo Done. DLLs copied to: %DEST%
echo.
dir "%DEST%\*.dll" /b

goto :cleanup_success

:cleanup_fail
echo.
echo Script finished with errors. Temp files kept at:
echo   %WORKDIR%
echo.
pause
exit /b 1

:cleanup_success
rmdir /s /q "%WORKDIR%" 2>nul
echo.
echo Temp files cleaned up.
echo.
pause
exit /b 0

:WINE_MENU
@echo off
setlocal DisableDelayedExpansion
echo ==========================
echo  Streamline files fetcher
echo ==========================
echo Wine / Linux

echo.
echo [1] Download latest Streamline DLLs
echo.
echo [2] Delete "streamline" folder
echo.
set "USER_CHOICE="
set /p "USER_CHOICE=Select an option (1 or 2): "
echo.
if "%USER_CHOICE%"=="1" goto :download
if "%USER_CHOICE%"=="2" goto :remove
echo ERROR: Invalid choice.
goto :failed

:download
set "SL_ACTION=download"
goto :launch

:remove
set "SL_ACTION=delete"
goto :launch

:launch
rem Reserve a fresh directory for the script and the completion report.
if not exist "Z:\tmp\" goto :no_tmp
set "SL_ID=%RANDOM%%RANDOM%%RANDOM%"
set "SL_DIR=Z:\tmp\slf_%SL_ID%"
mkdir "%SL_DIR%" || goto :failed
copy /y "%~f0" "%SL_DIR%\fetch.bat" >nul || goto :failed
set "SL_SOURCE=%~f0"
> "%SL_DIR%\request" set SL_SOURCE
set "SL_STATUS=%SL_DIR%\status"
set "SL_LOG=%SL_DIR%\log"

echo Starting native Linux operation via Wine...
echo (Waiting for completion; press a key to close when finished.)
echo.
rem Wine versions differ in their handling of /wait.
start "" /unix /bin/sh "/tmp/slf_%SL_ID%/fetch.bat" "%SL_ACTION%"
if errorlevel 1 goto :start_failed

set /a SL_COUNT=0
:poll
if exist "%SL_STATUS%" goto :completed
set /a SL_COUNT+=1
if %SL_COUNT% GEQ 15 if not exist "%SL_LOG%" goto :start_failed
if %SL_COUNT% GEQ 1800 goto :timeout
rem Wine timeout needs a console. Use loopback when stdin is redirected.
timeout /t 1 /nobreak >nul 2>nul
if errorlevel 1 ping -n 2 127.0.0.1 >nul 2>nul
if errorlevel 1 goto :missing_timeout
if %SL_COUNT% EQU 15 echo Linux worker is running. Waiting for confirmation...
if %SL_COUNT% EQU 60 echo Still running. Archive download or extraction may take time...
goto :poll

:completed
echo --- Download / install report ---
type "%SL_LOG%"
echo.
set "SL_CODE=1"
set /p SL_CODE=<"%SL_STATUS%"
if not "%SL_CODE%"=="0" goto :operation_failed
del /q "%SL_DIR%\request" "%SL_DIR%\fetch.bat" "%SL_STATUS%" "%SL_LOG%" >nul 2>nul
rmdir "%SL_DIR%"
echo SUCCESS: Operation completed.
echo.
echo Press any key to close this window...
pause >nul
exit /b 0

:operation_failed
echo ERROR: Linux operation returned code %SL_CODE%.
echo Worker log: "%SL_LOG%"
goto :failed

:no_tmp
echo ERROR: Wine's Z: drive does not expose /tmp on this system.
echo This portable BAT needs the usual Wine Z: to Unix root mapping.
goto :failed

:missing_timeout
echo ERROR: Cannot wait for the Linux worker.
echo Diagnostic log: "%SL_LOG%"
goto :failed

:start_failed
echo ERROR: Wine could not launch /bin/sh to run the Linux backend.
if exist "%SL_LOG%" type "%SL_LOG%"
echo Diagnostic log: "%SL_LOG%"
echo You can use the same file with: sh "%~nx0"
goto :failed

:timeout
echo ERROR: Timed out waiting for the Linux operation.
echo Check "%SL_LOG%" for troubleshooting.
goto :failed

:failed
echo.
echo ERROR: Operation failed.
echo.
pause
exit /b 1
WINE_BATCH
# POSIX shell entry point for Linux and Wine.
set -eu
umask 077

fatal() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

stage= jsonfile= listfile= status= part=
cleanup() {
  rc=$?
  [ -z "$listfile" ] || rm -f -- "$listfile" || :
  [ -z "$jsonfile" ] || rm -f -- "$jsonfile" || :
  [ -z "$stage" ] || rm -rf -- "$stage" || :
  [ -z "$part" ] || rm -f -- "$part" || :
  if [ -n "$status" ]; then
    printf '%s\n' "$rc" > "$status.tmp" && mv -f "$status.tmp" "$status"
  fi
}
trap cleanup EXIT

action=${1:-}
self=$0
case "$0" in
  /tmp/slf_*/fetch.bat)
    work=${0%/*}
    status="$work/status"
    exec > "$work/log" 2>&1
    IFS= read -r line < "$work/request" || fatal 'Could not read Wine BAT path.'
    cr=$(printf '\r')
    dos_path=${line#SL_SOURCE=}
    dos_path=${dos_path%"$cr"}
    command -v winepath >/dev/null 2>&1 || fatal 'winepath is missing.'
    self=$(winepath -u "$dos_path") || fatal 'Could not convert the Wine path.'
    [ -f "$self" ] || fatal "Original BAT not found: $self"
    ;;
esac

case "$self" in /*) : ;; *) self="$(pwd)/$self" ;; esac
root=$(CDPATH= cd -- "$(dirname -- "$self")" && pwd -P) || fatal 'Cannot locate BAT directory.'
dest="$root/streamline"
repo='NVIDIA-RTX/Streamline'
cache="${XDG_CACHE_HOME:-$HOME/.cache}/streamline-fetcher"

check_dest() {
  [ ! -L "$dest" ] || fatal 'Refusing to modify symbolic-link destination.'
  [ ! -e "$dest" ] || [ -d "$dest" ] || fatal 'Destination is not a directory.'
}

if [ -z "$action" ]; then
  printf '==========================\n Streamline files fetcher\n==========================\nLinux\n\n'
  printf '[1] Download latest Streamline DLLs\n\n[2] Delete "streamline" folder\n\n'
  printf 'Select an option (1 or 2): '
  IFS= read -r input || fatal 'No option selected.'
  case "$input" in 1) action=download ;; 2) action=delete ;; *) fatal 'Invalid selection.' ;; esac
fi
check_dest
if [ "$action" = delete ] || [ "$action" = remove ]; then
  if [ -d "$dest" ]; then
    printf 'Deleting %s\n' "$dest"
    rm -rf -- "$dest" || fatal 'Cannot delete streamline folder.'
    printf 'Done.\n'
  else
    printf 'No streamline folder exists. Nothing to remove.\n'
  fi
  exit 0
fi
[ "$action" = download ] || fatal 'Unknown action.'

command -v curl >/dev/null 2>&1 || fatal 'Missing curl.'
command -v unzip >/dev/null 2>&1 || fatal 'Missing unzip.'
command -v grep >/dev/null 2>&1 || fatal 'Missing grep.'
command -v sed >/dev/null 2>&1 || fatal 'Missing sed.'
mkdir -p -- "$dest" "$cache" || fatal 'Cannot create streamline/cache directory.'
printf 'Destination: %s\n' "$dest"

jsonfile=$(mktemp) || fatal 'Cannot create temporary release metadata file.'
printf '%s\n' '--- Looking up latest official release ---'
curl -fsSL --connect-timeout 20 --max-time 60 --retry 3 \
  -o "$jsonfile" "https://api.github.com/repos/$repo/releases/latest" \
  || fatal 'Could not query official GitHub releases.'
url=$(sed -nE 's|.*"browser_download_url"[[:space:]]*:[[:space:]]*"(https://github\.com/NVIDIA-RTX/Streamline/releases/download/[a-zA-Z0-9._-]+/streamline-sdk-v[0-9.]+\.zip)".*|\1|p' "$jsonfile" | head -n 1)
[ -n "$url" ] || fatal 'No Streamline SDK ZIP found in latest release.'
archive="$cache/${url##*/}"
[ ! -L "$archive" ] || fatal 'Refusing to use a symbolic link in the cache.'
if [ -f "$archive" ] && unzip -tqq "$archive" >/dev/null 2>&1; then
  printf 'Using cached archive: %s\n' "$archive"
else
  part=$(mktemp "$cache/download.XXXXXXXX") || fatal 'Cannot create download file.'
  curl -fL --progress-bar --connect-timeout 20 --retry 3 -o "$part" "$url" \
    || fatal 'Download failed.'
  unzip -tqq "$part" >/dev/null 2>&1 || fatal 'Downloaded ZIP is invalid.'
  mv -f -- "$part" "$archive" || fatal 'Cannot save archive to cache.'
  part=
fi

listfile=$(mktemp) || fatal 'Cannot create temporary file list.'
# bin/x64 may be at the ZIP root OR inside a parent directory.
unzip -Z1 "$archive" | grep -Ei '(^|/)bin/x64/[^/]+\.dll$' > "$listfile" \
  || fatal 'No DLLs found under bin/x64 (root or nested).'

stage=$(mktemp -d "$dest/.streamline_staging.XXXXXXXX") || fatal 'Cannot create staging directory.'
count=0
while IFS= read -r entry; do
  case "$entry" in *'*'*|*'?'*|*'['*|*'\\'*) fatal "Unsupported ZIP path: $entry" ;; esac
  filename=${entry##*/}
  case "$filename" in ''|.*|*[!a-zA-Z0-9._-]*) fatal "Unsafe DLL filename: $filename" ;; esac
  [ ! -e "$stage/$filename" ] || fatal "Duplicate DLL filename: $filename"
  unzip -p "$archive" "$entry" > "$stage/$filename" || fatal "Failed to extract $filename"
  [ -s "$stage/$filename" ] || fatal "Empty DLL: $filename"
  count=$((count + 1))
done < "$listfile"
[ "$count" -gt 0 ] || fatal 'No DLLs extracted.'

# Do not replace installed DLLs until all new ones are extracted successfully.
for file in "$stage"/*; do
  target="$dest/${file##*/}"
  [ ! -L "$target" ] || fatal "Refusing to overwrite symbolic link: $target"
  [ ! -e "$target" ] || [ -f "$target" ] || fatal "Unexpected destination: $target"
done
for file in "$stage"/*; do
  mv -f -- "$file" "$dest/" || fatal 'Failed to install DLL.'
done
printf 'SUCCESS: Installed %s Streamline DLLs in %s\n' "$count" "$dest"
