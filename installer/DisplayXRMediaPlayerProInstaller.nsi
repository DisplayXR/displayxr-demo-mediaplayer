; DXR Media Player Pro — Windows Installer
;
; Media Player Pro is the Media Player trunk built with MEDIAPLAYER_PRO=1 (docs/PRO.md).
; It ships its OWN installer and release tags (pro-v*) and is deliberately NOT part of
; the DisplayXR meta-bundle or versions.json. It installs side by side with the demo
; Media Player (different folder, registry keys, manifest and shortcut).
; Copyright 2026, DisplayXR
; SPDX-License-Identifier: Apache-2.0
;
; Build: makensis /DVERSION=0.1.0 /DBIN_DIR=<build-dir> /DSOURCE_DIR=<repo-root> /DOUTPUT_DIR=<output-dir> DisplayXRMediaPlayerProInstaller.nsi
;
; Hard-prereqs the DisplayXR runtime (HKLM\Software\DisplayXR\Runtime\InstallPath) and
; warns below MIN_RUNTIME_VERSION (HKLM ...\Runtime "Version").
; Installs the Pro exe + its runtime DLLs (SDL3 + FFmpeg) + a bundled sample
; stereo image to Program Files\DisplayXR\Apps\MediaPlayerPro\. Drops a
; registered-mode app manifest under %ProgramData%\DisplayXR\apps\ so the
; DisplayXR Shell launcher discovers the tile (system-wide; installer is elevated).
;
; The OpenXR loader is statically linked into the exe (the CMake build fetches +
; builds the Khronos loader from source), so — unlike the model/gauss demos —
; there is no openxr_loader.dll to ship next to the exe.

; Unicode installer (#251): an ANSI one turned text outside the system code page (a path,
; a user name) into mojibake. This file starts with a UTF-8 BOM: without one, makensis
; reads it in the system code page and mangles every non-ASCII character in it.
Unicode true

!ifndef VERSION
    !define VERSION "0.0.0"
!endif
!ifndef VERSION_MAJOR
    !define VERSION_MAJOR "0"
!endif
!ifndef VERSION_MINOR
    !define VERSION_MINOR "0"
!endif
!ifndef VERSION_PATCH
    !define VERSION_PATCH "0"
!endif

!ifndef BIN_DIR
    !define BIN_DIR "${__FILEDIR__}\..\build\Release"
!endif
!ifndef SOURCE_DIR
    !define SOURCE_DIR "${__FILEDIR__}\.."
!endif
!ifndef OUTPUT_DIR
    !define OUTPUT_DIR "${__FILEDIR__}"
!endif

;--------------------------------
; Code signing (SIGN_CMD passed from build-installer.bat; empty/absent =
; unsigned build). SIGN_CMD carries no secret — on a signing-capable build
; machine it points at the configured signer; elsewhere it is absent and the
; build is unsigned.
;
; The installer .exe is signed via !finalize. The UNINSTALLER is signed via a
; two-pass build instead of !uninstfinalize (which is unreliable — the
; uninstaller NSIS writes at install time inherits the signed installer's
; cert-table pointer, which can dangle past the smaller uninstaller file =>
; effectively unsigned): compile an INNER installer whose only job is to
; WriteUninstaller to %TEMP% and Quit; run it; sign that %TEMP%\Uninstall.exe;
; then File-include the pre-signed uninstaller in the real pass. INNER is
; RequestExecutionLevel user so it never triggers UAC from makensis.
!ifndef INNER
    !ifdef SIGN_CMD
        !if "${SIGN_CMD}" != ""
            !finalize '${SIGN_CMD} "%1"'
            !makensis '-DINNER "-DVERSION=${VERSION}" "-DVERSION_MAJOR=${VERSION_MAJOR}" "-DVERSION_MINOR=${VERSION_MINOR}" "-DVERSION_PATCH=${VERSION_PATCH}" "-DSOURCE_DIR=${SOURCE_DIR}" "-DBIN_DIR=${BIN_DIR}" "-DOUTPUT_DIR=${OUTPUT_DIR}" "${__FILE__}"' = 0
            !system '"$%TEMP%\DisplayXRMediaPlayerProSetup_inner.exe"' = 2
            !system '${SIGN_CMD} "$%TEMP%\Uninstall.exe"' = 0
            !define USE_PRESIGNED_UNINST
        !endif
    !endif
!endif

;--------------------------------
; General

Name "DXR Media Player Pro ${VERSION}"
!ifdef INNER
    ; Throwaway inner installer: only emits the uninstaller to %TEMP%.
    OutFile "$%TEMP%\DisplayXRMediaPlayerProSetup_inner.exe"
    RequestExecutionLevel user
!else
    OutFile "${OUTPUT_DIR}\DisplayXRMediaPlayerProSetup-${VERSION}.exe"
    RequestExecutionLevel admin
!endif
InstallDir "$PROGRAMFILES64\DisplayXR\Apps\MediaPlayerPro"
InstallDirRegKey HKLM "Software\DisplayXR\Apps\MediaPlayerPro" "InstallPath"
ShowInstDetails show
ShowUninstDetails show

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!include "WordFunc.nsh"

; The runtime this release is checked against (#169): 2.61 keys display calibration
; by the display's stable key. A warning, not a gate (see .onInit).
!ifndef MIN_RUNTIME_VERSION
    !define MIN_RUNTIME_VERSION "2.61.0"
!endif

;--------------------------------
; Abort a pre-flight check without ever showing a modal in silent mode.
;
; NSIS does NOT suppress MessageBox under /S — it shows and blocks forever.
; The DisplayXR meta-bundle runs every child installer as
; `ExecWait '<child> /S'` and aborts the chain on a non-zero exit, so a modal
; here would hang the ENTIRE bundle against a window nobody can see. In silent
; mode set a distinct exit code instead; the bundle already surfaces that as
; "<component> installer exited with code $0. Aborting bundle."
;
; Codes: 3 = not 64-bit, 4 = runtime absent, 5 = runtime below the floor.
; (2 is reserved — the INNER uninstaller-emitting pass exits 2 by design.)
!macro AbortWithReason CODE MSG
    ${If} ${Silent}
        SetErrorLevel ${CODE}
    ${Else}
        MessageBox MB_ICONSTOP "${MSG}"
    ${EndIf}
    Abort
!macroend

;--------------------------------
; UI

!define MUI_ABORTWARNING

; Installer / wizard / uninstaller icon + wizard artwork — DisplayXR icon v3.
!define MUI_ICON   "${SOURCE_DIR}\displayxr\icon_pro.ico"
!define MUI_UNICON "${SOURCE_DIR}\displayxr\icon_pro_uninstall.ico"
!define MUI_HEADERIMAGE
!define MUI_HEADERIMAGE_RIGHT
!define MUI_HEADERIMAGE_BITMAP "${SOURCE_DIR}\installer\assets\pro\nsis_header.bmp"
!define MUI_WELCOMEFINISHPAGE_BITMAP   "${SOURCE_DIR}\installer\assets\pro\nsis_welcome.bmp"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${SOURCE_DIR}\installer\assets\pro\nsis_welcome.bmp"
!define MUI_WELCOMEPAGE_TITLE "DXR Media Player Pro Setup"
!define MUI_WELCOMEPAGE_TEXT "This will install DXR Media Player Pro, the 3D monitoring and review player for the DisplayXR runtime.$\r$\n$\r$\nThe DisplayXR runtime must be installed first."

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

;--------------------------------
; Pre-flight: hard-prereq the runtime

Function .onInit
!ifdef INNER
    ; Inner pass only: emit the uninstaller to %TEMP% (the binary that gets
    ; signed and File-included by the real pass) then bail — no UI, no install.
    ; This whole path is absent from the real installer.
    SetSilent silent
    WriteUninstaller "$%TEMP%\Uninstall.exe"
    Quit
!endif
    ${IfNot} ${RunningX64}
        !insertmacro AbortWithReason 3 "DisplayXR requires 64-bit Windows."
    ${EndIf}

    ; HKLM\Software\DisplayXR\Runtime\InstallPath is set by the runtime
    ; installer. NSIS is a 32-bit executable so HKLM access is silently
    ; redirected through WOW6432Node by default; the runtime writes to the
    ; 64-bit view, so switch views to match.
    SetRegView 64
    ReadRegStr $0 HKLM "Software\DisplayXR\Runtime" "InstallPath"
    SetRegView 32
    ${If} $0 == ""
        !insertmacro AbortWithReason 4 "DisplayXR runtime is not installed.$\r$\n$\r$\nInstall the DisplayXR runtime first, then re-run this installer.$\r$\n$\r$\nGet it from:$\r$\nhttps://github.com/DisplayXR/displayxr-runtime/releases"
    ${EndIf}
    ; Presence is the only hard gate. The runtime version is a warning (#169):
    ; ${MIN_RUNTIME_VERSION} keys display calibration by the display's stable key; an
    ; older runtime falls back to the device name, so a calibration .cube can be
    ; applied to the wrong panel. Interactive: warn, default to No, let the user go
    ; on. Silent (the bundle, which installs the runtime first): go on, no modal.
    SetRegView 64
    ReadRegStr $1 HKLM "Software\DisplayXR\Runtime" "Version"
    SetRegView 32
    ; A dev runtime stamps "2.61.0-3-gabc123" or "2.61.0+3.gabc123": compare X.Y.Z.
    ${WordFind} "$1" "-" "+1{" $2
    ${WordFind} "$2" "+" "+1{" $2
    StrCpy $3 "2"  ; no version value at all: treat as older
    ${If} $2 != ""
        ${VersionCompare} "$2" "${MIN_RUNTIME_VERSION}" $3  ; 2 = installed is older
    ${EndIf}
    ${If} $3 == "2"
    ${AndIfNot} ${Silent}
        ${If} $1 == ""
            StrCpy $1 "unknown"
        ${EndIf}
        MessageBox MB_YESNO|MB_ICONEXCLAMATION|MB_DEFBUTTON2 "Media Player Pro needs DisplayXR runtime ${MIN_RUNTIME_VERSION} or newer; version $1 is installed.$\r$\n$\r$\nWith an older runtime, display calibration is keyed by the display's device name instead of its stable key, so a calibration can be applied to the wrong panel.$\r$\n$\r$\nUpdate the runtime from https://github.com/DisplayXR/displayxr-runtime/releases$\r$\n$\r$\nInstall anyway?" IDYES runtime_floor_ok
        Abort
    ${EndIf}
    runtime_floor_ok:
FunctionEnd

;--------------------------------
; Install

Section "DXR Media Player Pro" SecPro
    SectionIn RO

    SetRegView 64
    SetShellVarContext all

    ; Kill any running instance so we can overwrite the exe + DLLs.
    nsExec::ExecToLog 'taskkill /f /im mediaplayer_pro_handle_vk_win.exe'
    Pop $0

    SetOutPath "$INSTDIR"
    File "${BIN_DIR}\mediaplayer_pro_handle_vk_win.exe"
    ; Runtime DLLs the CMake build stages next to the exe: SDL3 + the FFmpeg
    ; shared libs (libav*/libsw*). Wildcards keep us version-agnostic as the
    ; FFmpeg soname bumps (e.g. avcodec-62.dll).
    File "${BIN_DIR}\SDL3.dll"
    File "${BIN_DIR}\avcodec-*.dll"
    File "${BIN_DIR}\avformat-*.dll"
    File "${BIN_DIR}\avutil-*.dll"
    File "${BIN_DIR}\swscale-*.dll"
    File "${BIN_DIR}\swresample-*.dll"
    ; Licences of OpenColorIO and its dependencies, linked statically into the exe.
    File /nonfatal "${BIN_DIR}\OCIO-THIRD-PARTY-NOTICES.txt"

    ; Bundled sample stereo image (auto-loaded by the Start Menu shortcut).
    File "${SOURCE_DIR}\assets\test_LR_2x1.png"

    ; Sidecar workspace manifest + real logos next to the exe (manifest spec:
    ; <exe-dir>\displayxr\; generated by /make-app-logos from a live capture).
    SetOutPath "$INSTDIR\displayxr"
    File "${SOURCE_DIR}\displayxr\icon_pro.png"
    File "${SOURCE_DIR}\displayxr\icon_pro_sbs.png"
    ; idle.png + logo.png back the no-media idle screen (LoadIdleLogo resolves them at
    ; <exe-dir>\displayxr\); without them the app falls back to the RED|BLUE test pattern.
    File "${SOURCE_DIR}\displayxr\idle.png"
    File "${SOURCE_DIR}\displayxr\logo.png"
    File "${SOURCE_DIR}\displayxr\mediaplayer_pro_handle_vk_win.displayxr.json"
    SetOutPath "$INSTDIR"

    ; Registered-mode app manifest under %ProgramData%\DisplayXR\apps\ so the
    ; shell launcher discovers the tile on workspace activate (manifest spec §2.2).
    ; Registered mode uses app-specific icon names in the shared dir.
    CreateDirectory "$APPDATA\DisplayXR\apps"
    SetOutPath "$APPDATA\DisplayXR\apps"
    File /oname=mediaplayer-pro.png "${SOURCE_DIR}\displayxr\icon_pro.png"
    File /oname=mediaplayer-pro_sbs.png "${SOURCE_DIR}\displayxr\icon_pro_sbs.png"
    SetOutPath "$INSTDIR"
    FileOpen $0 "$APPDATA\DisplayXR\apps\mediaplayer-pro.displayxr.json" w
    FileWrite $0 '{$\r$\n'
    FileWrite $0 '  "schema_version": 1,$\r$\n'
    FileWrite $0 '  "name": "Media Player Pro",$\r$\n'
    FileWrite $0 '  "type": "3d",$\r$\n'
    FileWrite $0 '  "category": "app",$\r$\n'
    FileWrite $0 '  "display_mode": "auto",$\r$\n'
    FileWrite $0 '  "description": "3D monitoring and review: live stereo cameras and streams, stereo files, LUT and CDL looks, convergence and QC views.",$\r$\n'
    FileWrite $0 '  "icon": "mediaplayer-pro.png",$\r$\n'
    FileWrite $0 '  "icon_3d": "mediaplayer-pro_sbs.png",$\r$\n'
    FileWrite $0 '  "icon_3d_layout": "sbs-lr",$\r$\n'
    ; Forward slashes so the JSON parses with any strict library.
    ${WordReplace} "$INSTDIR" "\" "/" "+" $1
    FileWrite $0 '  "exe_path": "$1/mediaplayer_pro_handle_vk_win.exe"$\r$\n'
    FileWrite $0 '}$\r$\n'
    FileClose $0

    ; Registry breadcrumbs.
    SetRegView 64
    WriteRegStr HKLM "Software\DisplayXR\Apps\MediaPlayerPro" "InstallPath" "$INSTDIR"
    WriteRegStr HKLM "Software\DisplayXR\Apps\MediaPlayerPro" "Version" "${VERSION}"

    ; Add/Remove Programs entry.
    ; In a signed build, install the pre-signed uninstaller produced by the
    ; inner pass (two-pass signing — see the code-signing block in the header);
    ; otherwise (unsigned build / CI) write it normally. $OUTDIR is already
    ; $INSTDIR here, but set it explicitly so File /oname can't be misdirected.
!ifdef USE_PRESIGNED_UNINST
    SetOutPath "$INSTDIR"
    File "/oname=Uninstall.exe" "$%TEMP%\Uninstall.exe"
!else
    WriteUninstaller "$INSTDIR\Uninstall.exe"
!endif
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "DisplayName" "DXR Media Player Pro"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "QuietUninstallString" "$\"$INSTDIR\Uninstall.exe$\" /S"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "DisplayIcon" "$INSTDIR\mediaplayer_pro_handle_vk_win.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "Publisher" "DisplayXR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "DisplayVersion" "${VERSION}"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "VersionMajor" ${VERSION_MAJOR}
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "VersionMinor" ${VERSION_MINOR}
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "NoModify" 1
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "NoRepair" 1
    ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
    IntFmt $0 "0x%08X" $0
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro" \
        "EstimatedSize" "$0"
SectionEnd

; The live DaVinci Resolve panel (docs/PRO.md, "Resolve panel"). A copy always goes in the
; install dir; when Resolve is installed it also goes where Resolve Studio looks for
; Workflow Integration plugins, so it shows in Workspace > Workflow Integrations.
Section "DaVinci Resolve panel" SecResolve
    SetShellVarContext all
    SetOutPath "$INSTDIR\tools\resolve"
    File "${SOURCE_DIR}\tools\resolve\DisplayXR_Station_Panel.py"
    ${If} ${FileExists} "$APPDATA\Blackmagic Design\DaVinci Resolve\Support\*.*"
        CreateDirectory "$APPDATA\Blackmagic Design\DaVinci Resolve\Support\Workflow Integration Plugins"
        SetOutPath "$APPDATA\Blackmagic Design\DaVinci Resolve\Support\Workflow Integration Plugins"
        File "${SOURCE_DIR}\tools\resolve\DisplayXR_Station_Panel.py"
    ${EndIf}
    SetOutPath "$INSTDIR"
SectionEnd

; The station acceptance kit (#142, docs/STATION-ACCEPTANCE.md): run on a new station with
;   powershell -ExecutionPolicy Bypass -File "<install dir>\tools\acceptance\station_acceptance.ps1" -DeckLink
; It finds the installed player through HKLM\Software\DisplayXR\Apps\MediaPlayerPro.
Section "Station acceptance kit" SecAcceptance
    SetShellVarContext all
    SetOutPath "$INSTDIR\tools\acceptance"
    File "${SOURCE_DIR}\scripts\station_acceptance.ps1"
    File "${SOURCE_DIR}\docs\STATION-ACCEPTANCE.md"
    SetOutPath "$INSTDIR"
SectionEnd

Section "Shortcuts" SecShortcut
    SetShellVarContext all
    ; Shortcut working dir = $OUTPATH at CreateShortCut time; pin it to the install dir.
    SetOutPath "$INSTDIR"
    ; Pre-rename names (before "DXR Media Player Pro"): an upgrade would otherwise leave
    ; the old .lnk files behind next to the new ones.
    Delete "$SMPROGRAMS\DisplayXR\Media Player Pro.lnk"
    Delete "$SMPROGRAMS\DisplayXR\Media Player Pro (10-bit).lnk"
    Delete "$DESKTOP\Media Player Pro.lnk"
    CreateDirectory "$SMPROGRAMS\DisplayXR"
    ; Launch with no argument so the app opens on the DisplayXR idle screen (mark +
    ; "Media Player"); the user opens media via the in-app picker (Open / Ctrl+O).
    CreateShortCut "$SMPROGRAMS\DisplayXR\DXR Media Player Pro.lnk" \
        "$INSTDIR\mediaplayer_pro_handle_vk_win.exe" "" \
        "$INSTDIR\mediaplayer_pro_handle_vk_win.exe" 0
    ; The same app with a 10-bit panel atlas (#143; runtime 2.53+ / Leia plug-in 2.17+).
    ; A second shortcut, not the default, until the hardware validation pass (#142).
    CreateShortCut "$SMPROGRAMS\DisplayXR\DXR Media Player Pro (10-bit).lnk"         "$INSTDIR\mediaplayer_pro_handle_vk_win.exe" "--10bit"         "$INSTDIR\mediaplayer_pro_handle_vk_win.exe" 0
    ; Desktop shortcut (the main one, not the 10-bit variant). All-users context, so it
    ; lands on the Public desktop (matches the HKLM install and the Start-menu entries).
    CreateShortCut "$DESKTOP\DXR Media Player Pro.lnk" \
        "$INSTDIR\mediaplayer_pro_handle_vk_win.exe" "" \
        "$INSTDIR\mediaplayer_pro_handle_vk_win.exe" 0
SectionEnd

;--------------------------------
; Uninstall

Section "Uninstall"
    SetRegView 64
    SetShellVarContext all

    nsExec::ExecToLog 'taskkill /f /im mediaplayer_pro_handle_vk_win.exe'
    Pop $0

    ; The DisplayXR Shell scans %ProgramData%\DisplayXR\apps\ and may hold an
    ; open handle to the manifest; kill it so the Delete below can't silently
    ; fail (mirrors the model/gauss demos). /REBOOTOK as belt-and-suspenders.
    nsExec::ExecToLog 'taskkill /f /im displayxr-shell.exe'
    Pop $0
    Sleep 500
    Delete /REBOOTOK "$APPDATA\DisplayXR\apps\mediaplayer-pro.displayxr.json"
    Delete /REBOOTOK "$APPDATA\DisplayXR\apps\mediaplayer-pro.png"
    Delete /REBOOTOK "$APPDATA\DisplayXR\apps\mediaplayer-pro_sbs.png"
    RMDir "$APPDATA\DisplayXR\apps"

    ; Remove install dir contents.
    Delete "$INSTDIR\mediaplayer_pro_handle_vk_win.exe"
    Delete "$INSTDIR\*.dll"
    Delete "$INSTDIR\OCIO-THIRD-PARTY-NOTICES.txt"
    Delete "$INSTDIR\test_LR_2x1.png"
    Delete "$INSTDIR\displayxr\icon.png"
    Delete "$INSTDIR\displayxr\icon_sbs.png"
    Delete "$INSTDIR\displayxr\icon_pro.png"
    Delete "$INSTDIR\displayxr\icon_pro_sbs.png"
    Delete "$INSTDIR\displayxr\idle.png"
    Delete "$INSTDIR\displayxr\logo.png"
    Delete "$INSTDIR\displayxr\mediaplayer_pro_handle_vk_win.displayxr.json"
    RMDir "$INSTDIR\displayxr"
    Delete "$INSTDIR\tools\resolve\DisplayXR_Station_Panel.py"
    RMDir "$INSTDIR\tools\resolve"
    Delete "$INSTDIR\tools\acceptance\station_acceptance.ps1"
    Delete "$INSTDIR\tools\acceptance\STATION-ACCEPTANCE.md"
    RMDir "$INSTDIR\tools\acceptance"
    RMDir "$INSTDIR\tools"
    Delete "$APPDATA\Blackmagic Design\DaVinci Resolve\Support\Workflow Integration Plugins\DisplayXR_Station_Panel.py"
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"
    RMDir "$PROGRAMFILES64\DisplayXR\Apps"

    ; Start-menu + desktop shortcuts (current names and the pre-rename names).
    Delete "$SMPROGRAMS\DisplayXR\DXR Media Player Pro.lnk"
    Delete "$SMPROGRAMS\DisplayXR\DXR Media Player Pro (10-bit).lnk"
    Delete "$SMPROGRAMS\DisplayXR\Media Player Pro.lnk"
    Delete "$SMPROGRAMS\DisplayXR\Media Player Pro (10-bit).lnk"
    Delete "$DESKTOP\DXR Media Player Pro.lnk"
    Delete "$DESKTOP\Media Player Pro.lnk"
    ; Don't RMDir $SMPROGRAMS\DisplayXR — the runtime's own shortcuts may live there.

    DeleteRegKey HKLM "Software\DisplayXR\Apps\MediaPlayerPro"
    DeleteRegKey /ifempty HKLM "Software\DisplayXR\Apps"
    DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRMediaPlayerPro"
SectionEnd

;--------------------------------
; Version metadata

VIProductVersion "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_PATCH}.0"
VIAddVersionKey "ProductName" "DXR Media Player Pro"
VIAddVersionKey "CompanyName" "DisplayXR"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026 DisplayXR"
VIAddVersionKey "FileDescription" "DXR Media Player Pro Installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
