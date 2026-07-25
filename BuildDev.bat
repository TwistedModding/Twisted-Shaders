@echo off
rem One-click developer build: fully optimized DLL + AIO folder in
rem build\ALL\aio ready to copy into a mod folder. Configures on first run.
rem
rem Deliberately does NOT set SKIP_CONFIGURE: this wrapper produces the AIO
rem folder that gets deployed, and the feature-asset globs (FEATURE_PATHS,
rem _AIO_PACKAGE_FILES, _feature_files) are not CONFIGURE_DEPENDS. Only the
rem shader globs are. Skipping configure on a warm tree would silently drop a
rem new feature directory or a new non-shader asset (ParticleLights .ini,
rem heightmap .dds) from the deployed AIO. BuildDevFast/BuildDebug are DLL-only,
rem so they keep the skip.
setlocal
call "%~dp0BuildRelease.bat" Dev ALL
set "exit_code=%ERRORLEVEL%"
endlocal & exit /b %exit_code%
