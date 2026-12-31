; Installer for the Mark of Kri port. Run by build_installer.py, which passes VERSION, NUMBER (without -alpha), PAYLOAD, WELCOME, OUTPUT, REMOVAL, ADDONS and RENDERERS.
; Per user, no administrator rights, no downloads. It contains no file of the game (DESIGN.md).
;
; Silent use: MarkOfKri_Setup.exe /S [/DESKTOPSHORTCUT] [/RENDERERS=<list>] [/ADDONS=<list>] [/D=<folder>]      uninstall.exe /S [/DELETESAVES] [/DELETESETTINGS] [/DELETEREPORTS]
; /DESKTOPSHORTCUT: a desktop shortcut once the game is built. In the setup window it is a check box.
; /ADDONS: all, none, preset, or ids with commas (mok_addons.h). Without it a new install gets preset, and an update keeps the choice.
; /RENDERERS: vulkan, d3d11, both with a comma, cpu, or auto: what a check of this PC recommends. Without it an update keeps the choice, and a
; new install does the same as with auto. The check never stops an install: when it fails, Direct3D 11 is used.
; Exit codes: 0 done, 1 cancelled, 3 the folder has other files, 4 not enough disk space, 7 the game is running, 8 cannot write, 9 installed, but the add-ons were not saved,
; 10 installed as with auto, because /RENDERERS has an unknown name.
;
; Without /S the player sees MokSetup.exe, which looks like the launcher (setup\setup_look.h). It asks everything and then starts this
; file once more with /S and the answers. The pages here are for a PC where that window cannot be shown (no Direct3D 11).
Unicode true
!include MUI2.nsh
!include LogicLib.nsh
!include FileFunc.nsh
!include nsDialogs.nsh
!include x64.nsh
!include WinVer.nsh

!define NAME "Mark of Kri (PC port)"
!define REGKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\MarkOfKriPort"
; While building, the compiler's work files need this much as well (WORK_BYTES in mokbuild.py).
!define BUILD_MB 1200
!ifndef EXTRA_MB
  !define EXTRA_MB 0 ; the tests set a huge number here to see a full disk
!endif

Name "${NAME}"
OutFile "${OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\MarkOfKri"
InstallDirRegKey HKCU "${REGKEY}" "InstallLocation"
RequestExecutionLevel user
ManifestSupportedOS Win10
ManifestDPIAware true
ManifestLongPathAware true
SetCompressor /SOLID lzma
SetCompressorDictSize 64
ShowInstDetails show
ShowUninstDetails show
VIProductVersion "${NUMBER}.0"
VIAddVersionKey "ProductName" "${NAME}"
VIAddVersionKey "FileDescription" "${NAME} setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "See the licenses folder. Not affiliated with the makers of the game."

Var RegKey ; REGKEY; the tests get entries of their own
Var Menu
Var DeleteSaves
Var DeleteSettings
Var DeleteReports
Var SavesBox
Var SettingsBox
Var ReportsBox

!define ICON "${PAYLOAD}\MarkOfKri.ico" ; build_installer.py takes it from launcher\assets
!define MUI_ABORTWARNING
!define MUI_ICON "${ICON}"
!define MUI_UNICON "${ICON}"
!define MUI_WELCOMEFINISHPAGE_BITMAP "${WELCOME}"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${WELCOME}"
!define MUI_WELCOMEPAGE_TEXT "This installs the PC port and then builds the game on this PC from your own copy of The Mark of Kri (USA, SCUS-97140).$\r$\n$\r$\nHave the .iso image of your disc ready. The installer contains no part of the game.$\r$\n$\r$\nIf the port is installed already, it is updated or repaired; saves and settings are kept."
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${PAYLOAD}\licenses\LICENSE"
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE CheckFolder
!insertmacro MUI_PAGE_DIRECTORY
Page custom RendererPage RendererLeave
Page custom AddOnPage1 AddOnLeave
Page custom AddOnPage2 AddOnLeave
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_TEXT "One step is left: building the game from your own copy."
!define MUI_FINISHPAGE_RUN "$INSTDIR\MokSetup.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Choose my copy and build the game now"
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
UninstPage custom un.KeepPage un.KeepPageLeave
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; ---- Renderers. build_installer.py writes RendererEach, which calls a macro for every renderer:
; <macro> ID WORD LABEL ROW HERE, from the list the packed launcher gives (mok_renderers.h). HERE 0: not in this version.
; The page asks MokPcCheck.exe what this PC can run. mokbuild.py puts the chosen build in; the others stay in kit\runner.
!include "${RENDERERS}"
!macro RendererVar ID WORD LABEL ROW HERE
  Var Draw_${ID}
  Var DrawBox_${ID}
!macroend
!insertmacro RendererEach RendererVar
Var RenderersKnown ; the folder the boxes were set for
Var RenderersShown ; 1 when the player saw the page
Var PcBest         ; what the check recommends; empty when it failed
Var PcChecked

; $R3 = 1 when $R2 is one of the words in $R1, which have commas between them
Function WordIn
  StrCpy $R1 ",$R1,"
  StrCpy $R2 ",$R2,"
  StrLen $R4 $R2
  StrCpy $R5 0
  StrCpy $R3 0
  ${Do}
    StrCpy $R6 $R1 $R4 $R5
    ${If} $R6 == $R2
      StrCpy $R3 1
      ${ExitDo}
    ${EndIf}
    IntOp $R5 $R5 + 1
  ${LoopUntil} $R6 == ""
FunctionEnd

Function CheckPc
  ${If} $PcChecked == 1
    Return
  ${EndIf}
  StrCpy $PcChecked 1
  InitPluginsDir
  SetOutPath $PLUGINSDIR
  File "${PAYLOAD}\app\MokPcCheck.exe"
  ; It ends by itself after at most a minute; a second or two is usual.
  nsExec::Exec /TIMEOUT=70000 '"$PLUGINSDIR\MokPcCheck.exe" --format ini --out "$PLUGINSDIR\pc.ini"'
  Pop $0
  SetOutPath $TEMP ; so that the folder can be deleted
  ${If} $0 == 0
    ReadINIStr $PcBest "$PLUGINSDIR\pc.ini" "pc" "recommended"
  ${Else}
    Delete "$PLUGINSDIR\pc.ini"
  ${EndIf}
FunctionEnd

!macro RendererFromSet ID WORD LABEL ROW HERE
  StrCpy $R1 $1
  StrCpy $R2 "${ID}"
  Call WordIn
  StrCpy $Draw_${ID} $R3
!macroend
!macro RendererFromLine ID WORD LABEL ROW HERE
  StrLen $2 "renderer=${WORD}"
  StrCpy $3 $1 $2
  StrCpy $4 $1 1 $2
  ${If} $3 == "renderer=${WORD}"
    ${If} $4 == "$\r"
    ${OrIf} $4 == "$\n"
    ${OrIf} $4 == ""
      ReadINIStr $3 "$PLUGINSDIR\pc.ini" "${ID}" "usable"
      ${If} $3 != "0"
      ${AndIf} ${HERE} == 1
        StrCpy $Draw_${ID} 1
      ${EndIf}
    ${EndIf}
  ${EndIf}
!macroend
; The choice of the install in $INSTDIR, else what is recommended. An install from before the choice had both renderers: the one its
; settings name is ticked too.
Function RenderersLoad
  ${If} $RenderersKnown == $INSTDIR
    Return
  ${EndIf}
  StrCpy $RenderersKnown $INSTDIR
  ReadINIStr $1 "$INSTDIR\setup.ini" "renderers" "set"
  ${If} $1 != ""
    !insertmacro RendererEach RendererFromSet
    Return
  ${EndIf}
  StrCpy $1 $PcBest
  ${If} $1 == ""
    StrCpy $1 "d3d11"
  ${EndIf}
  !insertmacro RendererEach RendererFromSet
  ClearErrors
  FileOpen $0 "$INSTDIR\data\pc_settings.ini" r
  ${IfNot} ${Errors}
    ${Do}
      ClearErrors
      FileRead $0 $1
      ${If} ${Errors}
        ${ExitDo}
      ${EndIf}
      !insertmacro RendererEach RendererFromLine
    ${Loop}
    FileClose $0
  ${EndIf}
FunctionEnd

!macro RendererBox ID WORD LABEL ROW HERE
  !define /math Y1 ${ROW} * 27
  !define /math Y1B ${Y1} + 20
  !define /math Y2 ${Y1B} + 10
  StrCpy $3 "${LABEL}"
  ${If} $PcBest == "${ID}"
    StrCpy $3 "$3 (recommended)"
  ${EndIf}
  ${NSD_CreateCheckbox} 0 ${Y1B}u 100% 9u "$3"
  Pop $DrawBox_${ID}
  SendMessage $DrawBox_${ID} ${WM_SETFONT} $2 0
  ${NSD_SetState} $DrawBox_${ID} $Draw_${ID}
  !if ${HERE} == 1
    StrCpy $3 ""
    ${If} $PcBest != ""
      ReadINIStr $3 "$PLUGINSDIR\pc.ini" "${ID}" "reason"
      ReadINIStr $4 "$PLUGINSDIR\pc.ini" "${ID}" "usable"
      ; One that was chosen before can always be taken out.
      ${If} $4 == "0"
      ${AndIf} $Draw_${ID} != 1
        EnableWindow $DrawBox_${ID} 0
      ${EndIf}
    ${EndIf}
  !else
    StrCpy $3 "Not available in this version."
    EnableWindow $DrawBox_${ID} 0
  !endif
  ${NSD_CreateLabel} 12u ${Y2}u 285u 16u "$3"
  Pop $0
  !undef Y1
  !undef Y1B
  !undef Y2
!macroend
Function RendererPage
  !insertmacro MUI_HEADER_TEXT "Renderer: what draws the game" "The game contains only what you tick here. You can change this later in the launcher, without internet."
  ${If} $PcChecked != 1
    Banner::show "Checking what this PC can run..."
    Call CheckPc
    Banner::destroy
  ${EndIf}
  Call RenderersLoad
  nsDialogs::Create 1018
  Pop $0
  CreateFont $2 "$(^Font)" "$(^FontSize)" 700
  ${If} $PcBest == ""
    StrCpy $1 "This PC could not be checked, so nothing is ruled out here. Direct3D 11 runs on most PCs."
  ${Else}
    ReadINIStr $1 "$PLUGINSDIR\pc.ini" "pc" "reason"
  ${EndIf}
  ${NSD_CreateLabel} 0 0 100% 18u "$1"
  Pop $0
  !insertmacro RendererEach RendererBox
  ReadINIStr $1 "$PLUGINSDIR\pc.ini" "pc" "notes"
  ${NSD_CreateLabel} 0 103u 100% 36u "$1$\r$\nWith nothing ticked the processor draws the game, at the PS2's own resolution."
  Pop $0
  nsDialogs::Show
FunctionEnd
!macro RendererRead ID WORD LABEL ROW HERE
  ${NSD_GetState} $DrawBox_${ID} $Draw_${ID}
!macroend
Function RendererLeave
  !insertmacro RendererEach RendererRead
  StrCpy $RenderersShown 1
FunctionEnd
!macro RendererList ID WORD LABEL ROW HERE
  ${If} $Draw_${ID} == 1
    StrCpy $5 "$5,${ID}"
  ${EndIf}
!macroend

; ---- Add-ons. build_installer.py writes AddOnEach, which calls a macro for every add-on:
; <macro> ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN, from the list the packed launcher gives (mok_addons.h).
; VULKAN 1: does nothing without that renderer. Such a box is grey then, and keeps its state for when the renderer is added.
!include "${ADDONS}"
!macro AddOnVar ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  Var On_${ID}
  Var Box_${ID}
!macroend
!insertmacro AddOnEach AddOnVar
Var AddOnsKnown ; the folder the boxes were set for
Var AddOnsShown ; 1 when the player saw the pages
Var AddOnPage

!macro AddOnPreset ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  StrCpy $On_${ID} $1
  ${If} $1 == "preset"
    StrCpy $On_${ID} ${PRESET}
  ${EndIf}
!macroend
!macro AddOnFromLine ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  StrLen $2 "addon.${ID}="
  StrCpy $3 $1 $2
  ${If} $3 == "addon.${ID}="
    StrCpy $3 $1 1 $2
    ${If} $3 == "0"
      StrCpy $On_${ID} 0
    ${Else}
      StrCpy $On_${ID} 1
    ${EndIf}
  ${EndIf}
!macroend
; The choice of the install in $INSTDIR; the usual one for a new install. A settings file without add-ons has them all.
Function AddOnsLoad
  ${If} $AddOnsKnown == $INSTDIR
    Return
  ${EndIf}
  StrCpy $AddOnsKnown $INSTDIR
  StrCpy $1 "preset"
  ${If} ${FileExists} "$INSTDIR\data\pc_settings.ini"
    StrCpy $1 1
  ${EndIf}
  !insertmacro AddOnEach AddOnPreset
  ${If} $1 == "preset"
    Return
  ${EndIf}
  ClearErrors
  FileOpen $0 "$INSTDIR\data\pc_settings.ini" r
  ${IfNot} ${Errors}
    ${Do}
      ClearErrors
      FileRead $0 $1
      ${If} ${Errors}
        ${ExitDo}
      ${EndIf}
      !insertmacro AddOnEach AddOnFromLine
    ${Loop}
    FileClose $0
  ${EndIf}
FunctionEnd

!macro AddOnBox ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  !if ${PAGE} == ${THISPAGE}
    !define /math Y1 ${ROW} * 20
    !define /math Y2 ${Y1} + 9
    ${NSD_CreateCheckbox} 0 ${Y1}u 100% 9u "${LABEL}"
    Pop $Box_${ID}
    SendMessage $Box_${ID} ${WM_SETFONT} $2 0
    ${NSD_SetState} $Box_${ID} $On_${ID}
    ${NSD_OnClick} $Box_${ID} AddOnClick
    StrCpy $3 "${TEXT}"
    !if ${VULKAN} == 1
      ${If} $Draw_vulkan != 1
        EnableWindow $Box_${ID} 0
        StrCpy $3 "Needs the Vulkan renderer, which is not ticked."
      ${EndIf}
    !endif
    ${NSD_CreateLabel} 12u ${Y2}u 285u 9u "$3"
    Pop $0
    !undef Y1
    !undef Y2
  !endif
!macroend
!macro AddOnShow ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  ${If} $AddOnPage == ${PAGE}
    ${NSD_SetState} $Box_${ID} $On_${ID}
  ${EndIf}
!macroend
!macro AddOnRead ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  ${If} $AddOnPage == ${PAGE}
    ${NSD_GetState} $Box_${ID} $On_${ID}
  ${EndIf}
!macroend
; A box that was ticked ticks what it needs; one that was unticked unticks what needs it. $1 is the box, $2 its id after that.
!macro AddOnClicked ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  ${If} $AddOnPage == ${PAGE}
  ${AndIf} $1 == $Box_${ID}
    StrCpy $2 "${ID}"
    !if "${NEEDS}" != ""
      ${If} $On_${ID} == 1
        StrCpy $On_${NEEDS} 1
      ${EndIf}
    !endif
  ${EndIf}
!macroend
!macro AddOnNeeds ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  !if "${NEEDS}" != ""
    ${If} $2 == "${NEEDS}"
    ${AndIf} $On_${NEEDS} == 0
      StrCpy $On_${ID} 0
    ${EndIf}
  !endif
!macroend
Function AddOnClick
  Pop $1
  StrCpy $2 ""
  !insertmacro AddOnEach AddOnRead
  !insertmacro AddOnEach AddOnClicked
  !insertmacro AddOnEach AddOnNeeds
  !insertmacro AddOnEach AddOnShow
FunctionEnd
!macro AddOnSet ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  StrCpy $5 1 ; a grey box stays as it is
  !if ${VULKAN} == 1
    ${If} $Draw_vulkan != 1
      StrCpy $5 0
    ${EndIf}
  !endif
  ${If} $AddOnPage == ${PAGE}
  ${AndIf} $5 == 1
    StrCpy $On_${ID} $4
  ${EndIf}
  !if "${NEEDS}" != "" ; as AddOnClick; what is needed stands before what needs it
    ${If} $AddOnPage == ${PAGE}
    ${AndIf} $5 == 1
    ${AndIf} $4 == 1
      StrCpy $On_${NEEDS} 1
    ${ElseIf} $On_${NEEDS} == 0
      StrCpy $On_${ID} 0
    ${EndIf}
  !endif
!macroend
Function AddOnAll
  Pop $0
  StrCpy $4 1
  !insertmacro AddOnEach AddOnSet
  !insertmacro AddOnEach AddOnShow
FunctionEnd
Function AddOnNone
  Pop $0
  StrCpy $4 0
  !insertmacro AddOnEach AddOnSet
  !insertmacro AddOnEach AddOnShow
FunctionEnd
Function AddOnLeave
  !insertmacro AddOnEach AddOnRead
  StrCpy $AddOnsShown 1
FunctionEnd
!macro AddOnPageFunction N
Function AddOnPage${N}
  Call AddOnsLoad
  StrCpy $AddOnPage ${N}
  !insertmacro MUI_HEADER_TEXT "Add-ons: ${ADDON_TITLE_${N}}" "Tick what you want. With nothing ticked the game is like the original. You can change this later in the launcher."
  nsDialogs::Create 1018
  Pop $0
  CreateFont $2 "$(^Font)" "$(^FontSize)" 700
  !define THISPAGE ${N}
  !insertmacro AddOnEach AddOnBox
  !undef THISPAGE
  ${NSD_CreateButton} 0 125u 60u 14u "Tick all"
  Pop $0
  ${NSD_OnClick} $0 AddOnAll
  ${NSD_CreateButton} 66u 125u 60u 14u "Untick all"
  Pop $0
  ${NSD_OnClick} $0 AddOnNone
  nsDialogs::Show
FunctionEnd
!macroend
!insertmacro AddOnPageFunction 1
!insertmacro AddOnPageFunction 2
!macro AddOnList ID PAGE ROW PRESET NEEDS LABEL TEXT VULKAN
  ${If} $On_${ID} == 1
    StrCpy $4 "$4,${ID}"
  ${EndIf}
!macroend

; Stops while FILE is there and cannot be opened for writing, which means that it is running.
!macro CheckUnused FILE
  !define UNUSED "unused_${__COUNTER__}"
  ${UNUSED}_again:
  IfFileExists "${FILE}" 0 ${UNUSED}_free
  ClearErrors
  FileOpen $0 "${FILE}" a
  IfErrors 0 ${UNUSED}_close
  MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "The game, its launcher or a build is still running. Close it, then choose Retry.$\r$\n$\r$\n${FILE}" /SD IDCANCEL IDRETRY ${UNUSED}_again
  SetErrorLevel 7
  Abort
  ${UNUSED}_close:
  FileClose $0
  ${UNUSED}_free:
  !undef UNUSED
!macroend

; An install of the port, also one that stopped half way. Not only uninstall.exe: other programs have a file of that name, and
; a folder taken for ours loses its kit\ and app\*.dll.
!macro _Installed _a _b _t _f
  !insertmacro _FileExists "" "$INSTDIR\uninstall.exe" "" `${_f}`
  !insertmacro _FileExists "" "$INSTDIR\MarkOfKri.ico" `${_t}` `${_f}`
!macroend
!define Installed `"" Installed ""`

; $R0 = 1 when the folder may be used: new, empty, an install of the port, or what its uninstaller left (saves, settings).
Function FolderIsOurs
  StrCpy $R0 1
  ${DirState} "$INSTDIR" $0
  ${If} $0 == 1
  ${AndIfNot} ${Installed}
  ${AndIfNot} ${FileExists} "$INSTDIR\data\original\*.*"
  ${AndIfNot} ${FileExists} "$INSTDIR\data\pc_settings.ini"
  ${AndIfNot} ${FileExists} "$INSTDIR\app\launcher.ini"
    StrCpy $R0 0
  ${EndIf}
FunctionEnd

; The tests set MOK_TEST_DESKTOP. They must never show a window (Git Bash, for one, turns "/S" into a path), unless they say with
; MOK_TEST_WINDOW that they run on a desktop of their own; and the entries of this user are not theirs.
!macro Entries
  StrCpy $RegKey "${REGKEY}"
  StrCpy $Menu "$SMPROGRAMS\Mark of Kri"
  ReadEnvStr $0 "MOK_TEST_DESKTOP"
  ${If} $0 != ""
    StrCpy $RegKey "${REGKEY}Test"
    StrCpy $Menu "$0 menu"
    ReadEnvStr $0 "MOK_TEST_WINDOW"
    ${If} $0 == ""
    ${AndIfNot} ${Silent}
      SetErrorLevel 2
      Quit
    ${EndIf}
  ${EndIf}
!macroend

; Shows MokSetup.exe from $PLUGINSDIR with ARGS and ends with it. Goes on here only when it could not be shown, or crashed.
!macro OwnWindow ARGS
  StrCpy $1 ""
  ReadEnvStr $0 "MOK_TEST_DESKTOP"
  ${If} $0 != ""
    ReadEnvStr $1 "MOK_TEST_SETUP" ; more arguments, for the tests
  ${EndIf}
  SetOutPath $PLUGINSDIR ; not in the folder that is installed or removed
  ClearErrors
  ExecWait '"$PLUGINSDIR\MokSetup.exe" ${ARGS} $1' $0
  SetOutPath $TEMP
  ${IfNot} ${Errors}
    ${If} $0 == 0
    ${OrIf} $0 == 1
      SetErrorLevel $0
      Quit
    ${EndIf}
  ${EndIf}
!macroend

Function .onInit
  !insertmacro Entries
  ${IfNot} ${RunningX64}
  ${OrIfNot} ${AtLeastBuild} 18362 ; UTF-8 paths in the game (activeCodePage)
    MessageBox MB_ICONSTOP "The port needs 64-bit Windows 10 version 1903 or later." /SD IDOK
    Abort
  ${EndIf}
  ${IfNot} ${Silent}
    InitPluginsDir
    SetOutPath $PLUGINSDIR
    File "${PAYLOAD}\MokSetup.exe"
    File "${PAYLOAD}\app\MokPcCheck.exe"
    File "${PAYLOAD}\licenses\LICENSE"
    SectionGetSize 0 $2
    IntOp $2 $2 / 1024
    IntOp $3 $2 * 2 ; unpacked beside its place first, then copied
    IntOp $2 $2 + ${BUILD_MB}
    IntOp $2 $2 + ${EXTRA_MB}
    !insertmacro OwnWindow '--install "$EXEPATH" --folder "$INSTDIR" --licence "$PLUGINSDIR\LICENSE" --pc-check "$PLUGINSDIR\MokPcCheck.exe" --space $2 --copy $3'
  ${EndIf}
FunctionEnd

Function CheckFolder
  Call FolderIsOurs
  ${If} $R0 == 0
    MessageBox MB_ICONEXCLAMATION "This folder already contains other files. Choose an empty or a new folder." /SD IDOK
    Abort
  ${EndIf}
  ${GetRoot} "$INSTDIR" $0
  ${DriveSpace} "$0\" "/D=F /S=M" $1
  SectionGetSize 0 $2
  IntOp $2 $2 / 1024
  IntOp $2 $2 + ${BUILD_MB}
  IntOp $2 $2 + ${EXTRA_MB}
  ${If} $1 < $2
    MessageBox MB_YESNO|MB_ICONEXCLAMATION "Installing and building need about $2 MB; $1 MB are free on $0. Continue anyway?" /SD IDNO IDYES +2
    Abort
  ${EndIf}
FunctionEnd

Section "Port"
  Call FolderIsOurs ; again, for /S /D=
  ${If} $R0 == 0
    DetailPrint "The folder contains other files: $INSTDIR"
    SetErrorLevel 3
    Abort
  ${EndIf}
  ${GetRoot} "$INSTDIR" $0
  ${DriveSpace} "$0\" "/D=F /S=M" $1
  SectionGetSize 0 $2
  IntOp $2 $2 / 1024
  IntOp $2 $2 + ${EXTRA_MB}
  ${If} $1 < $2 ; the page asked already, but /S has no page
    MessageBox MB_ICONSTOP "Not enough disk space: $2 MB are needed, $1 MB are free on $0." /SD IDOK
    SetErrorLevel 4
    Abort
  ${EndIf}
  !insertmacro CheckUnused "$INSTDIR\MokSetup.exe"
  !insertmacro CheckUnused "$INSTDIR\kit\python\python.exe"
  !insertmacro CheckUnused "$INSTDIR\app\MarkOfKriLauncher.exe"
  !insertmacro CheckUnused "$INSTDIR\app\ps2EntryRunner.exe"
  ; kit\ and the DLLs in app\ are only ours, so a new version replaces them whole. The built game stays: the next build
  ; sees whether it still fits. launcher.ini and data\ (saves, settings) are not touched.
  ${If} ${Installed}
    RMDir /r "$INSTDIR\kit"
    Rename "$INSTDIR\app\mok_game.dll" "$INSTDIR\app\mok_game.keep"
    Delete "$INSTDIR\app\*.dll"
    Rename "$INSTDIR\app\mok_game.keep" "$INSTDIR\app\mok_game.dll"
  ${EndIf}
  SetOutPath "$INSTDIR"
  File "${ICON}"
  WriteUninstaller "$INSTDIR\uninstall.exe" ; these two first: an install that stops half way can be repeated or removed
  ClearErrors
  File /r "${PAYLOAD}\*.*"
  ${If} ${Errors}
    MessageBox MB_ICONSTOP "Not every file could be written. Close programs that use the folder, check the free space, and run this installer again.$\r$\n$\r$\n$INSTDIR" /SD IDOK
    SetErrorLevel 8
    Abort
  ${EndIf}
  CreateDirectory "$INSTDIR\data"
  CreateDirectory "$Menu"
  SetOutPath "$INSTDIR\app"
  CreateShortcut "$Menu\Mark of Kri.lnk" "$INSTDIR\app\MarkOfKriLauncher.exe" "" "$INSTDIR\MarkOfKri.ico" 0
  SetOutPath "$INSTDIR"
  CreateShortcut "$Menu\Build or repair the game.lnk" "$INSTDIR\MokSetup.exe"
  CreateShortcut "$Menu\Uninstall.lnk" "$INSTDIR\uninstall.exe"
  WriteRegStr HKCU "$RegKey" "DisplayName" "${NAME}"
  WriteRegStr HKCU "$RegKey" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "$RegKey" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "$RegKey" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "$RegKey" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegStr HKCU "$RegKey" "DisplayIcon" "$INSTDIR\MarkOfKri.ico"
  WriteRegStr HKCU "$RegKey" "ModifyPath" '"$INSTDIR\app\MarkOfKriLauncher.exe" --addons'
  DeleteRegValue HKCU "$RegKey" "NoModify" ; of versions before the add-ons

  ; Only the wish is stored here; mokbuild.py makes the shortcut after a good build. "made" stays, so an update neither
  ; makes a second one nor brings back one that was deleted.
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/DESKTOPSHORTCUT" $1
  ${IfNot} ${Errors}
    ReadINIStr $1 "$INSTDIR\setup.ini" "desktop_shortcut" "state"
    ${If} $1 != "made"
      WriteINIStr "$INSTDIR\setup.ini" "desktop_shortcut" "state" "wanted"
    ${EndIf}
  ${EndIf}

  ; Renderers: from the page, else from /RENDERERS, else mokbuild.py keeps the choice or makes it. Before the add-ons, which look
  ; at what is in.
  ClearErrors
  ${GetOptions} $0 "/RENDERERS=" $5
  ${If} ${Errors}
    StrCpy $5 ""
  ${EndIf}
  ${If} $RenderersShown == 1
    StrCpy $5 ""
    !insertmacro RendererEach RendererList
    StrCpy $5 $5 "" 1
    ${If} $5 == ""
      StrCpy $5 "cpu"
    ${EndIf}
  ${EndIf}
  StrCpy $6 ""
  ${If} $5 != ""
    StrCpy $6 '--set "$5"'
  ${EndIf}
  ${If} $PcBest != ""
    StrCpy $6 '$6 --check "$PLUGINSDIR\pc.ini"'
  ${EndIf}
  nsExec::ExecToLog '"$INSTDIR\kit\python\python.exe" -I -B "$INSTDIR\kit\mokbuild.py" renderer $6'
  Pop $1
  ${If} $1 == 10
    DetailPrint "Unknown renderer in /RENDERERS=$5, so the one for this PC is used."
    nsExec::ExecToLog '"$INSTDIR\kit\python\python.exe" -I -B "$INSTDIR\kit\mokbuild.py" renderer --set auto'
    Pop $1
    SetErrorLevel 10
  ${EndIf}
  ${If} $1 != 0
    MessageBox MB_ICONEXCLAMATION "The renderer could not be put in place. Choose $\"Build or repair the game$\" in the Start menu, or run this installer again." /SD IDOK
    SetErrorLevel 8
  ${EndIf}
  ReadINIStr $6 "$INSTDIR\setup.ini" "renderers" "first" ; for a new settings file

  ; Add-ons: from the pages, else from /ADDONS, else the usual ones for a new install. An update without a new choice changes
  ; nothing. The launcher writes the file: it knows what each add-on starts with.
  ClearErrors
  ${GetOptions} $0 "/ADDONS=" $4
  ${If} ${Errors}
    StrCpy $4 ""
    ${IfNot} ${FileExists} "$INSTDIR\data\pc_settings.ini"
      StrCpy $4 "preset"
    ${EndIf}
  ${EndIf}
  ${If} $AddOnsShown == 1
    StrCpy $4 ""
    !insertmacro AddOnEach AddOnList
    StrCpy $4 $4 "" 1
    ${If} $4 == ""
      StrCpy $4 "none"
    ${EndIf}
  ${EndIf}
  ${If} $4 != ""
    nsExec::ExecToLog '"$INSTDIR\app\MarkOfKriLauncher.exe" --set-addons "$4" --settings "$INSTDIR\data\pc_settings.ini" --renderer "$6"'
    Pop $1
    ${If} $1 != 0
      DetailPrint "The add-ons could not be saved; choose them in the launcher."
      SetErrorLevel 9
    ${EndIf}
  ${EndIf}
SectionEnd

Function un.onInit
  !insertmacro Entries
  StrCpy $DeleteSaves 0
  StrCpy $DeleteSettings 0
  StrCpy $DeleteReports 0
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/DELETESAVES" $1
  ${IfNot} ${Errors}
    StrCpy $DeleteSaves 1
  ${EndIf}
  ClearErrors
  ${GetOptions} $0 "/DELETESETTINGS" $1
  ${IfNot} ${Errors}
    StrCpy $DeleteSettings 1
  ${EndIf}
  ClearErrors
  ${GetOptions} $0 "/DELETEREPORTS" $1
  ${IfNot} ${Errors}
    StrCpy $DeleteReports 1
  ${EndIf}
  ${IfNot} ${Silent}
    InitPluginsDir
    CopyFiles /SILENT "$INSTDIR\MokSetup.exe" "$PLUGINSDIR"
    !insertmacro OwnWindow '--uninstall "$EXEPATH" --folder "$INSTDIR"'
  ${EndIf}
FunctionEnd

Function un.KeepPage
  !insertmacro MUI_HEADER_TEXT "Saves and settings" "They stay on this PC unless you choose otherwise."
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateLabel} 0 0 100% 36u "The port, the game built from your copy and the extracted game program are removed. Your disc image is not touched.$\r$\nSaves and settings stay in $INSTDIR, and a later install in the same folder uses them again."
  Pop $0
  ${NSD_CreateCheckbox} 0 50u 100% 12u "Also delete my saved games (cannot be undone)"
  Pop $SavesBox
  ${NSD_CreateCheckbox} 0 68u 100% 12u "Also delete my settings and mods"
  Pop $SettingsBox
  ${NSD_CreateCheckbox} 0 86u 100% 12u "Also delete the crash reports"
  Pop $ReportsBox
  nsDialogs::Show
FunctionEnd

Function un.KeepPageLeave
  ${NSD_GetState} $SavesBox $0
  StrCpy $DeleteSaves 0
  ${If} $0 == ${BST_CHECKED}
    MessageBox MB_YESNO|MB_ICONEXCLAMATION|MB_DEFBUTTON2 "Delete all saved games of the port? This cannot be undone." /SD IDNO IDYES +2
    Abort
    StrCpy $DeleteSaves 1
  ${EndIf}
  ${NSD_GetState} $SettingsBox $0
  StrCpy $DeleteSettings 0
  ${If} $0 == ${BST_CHECKED}
    StrCpy $DeleteSettings 1
  ${EndIf}
  ${NSD_GetState} $ReportsBox $0
  StrCpy $DeleteReports 0
  ${If} $0 == ${BST_CHECKED}
    StrCpy $DeleteReports 1
  ${EndIf}
FunctionEnd

; Deletes the files and folders in FOLDER whose names fit PATTERN.
!macro DeleteMatching FOLDER PATTERN
  FindFirst $0 $1 "${FOLDER}\${PATTERN}"
  ${DoWhile} $1 != ""
    ${If} ${FileExists} "${FOLDER}\$1\*.*"
      RMDir /r "${FOLDER}\$1"
    ${Else}
      Delete "${FOLDER}\$1"
    ${EndIf}
    FindNext $0 $1
  ${Loop}
  FindClose $0
!macroend

Section "Uninstall"
  !insertmacro CheckUnused "$INSTDIR\MokSetup.exe"
  !insertmacro CheckUnused "$INSTDIR\kit\python\python.exe"
  !insertmacro CheckUnused "$INSTDIR\app\MarkOfKriLauncher.exe"
  !insertmacro CheckUnused "$INSTDIR\app\ps2EntryRunner.exe"

  ; The desktop shortcut, if it is there and still leads to this install. Needs kit\, so it goes first.
  nsExec::Exec '"$INSTDIR\kit\python\python.exe" -I -B "$INSTDIR\kit\mokbuild.py" unshortcut'
  Pop $0
  Delete "$INSTDIR\setup.ini"
  Delete "$INSTDIR\setup.ini.tmp"

  ; Installed files, by name (written by build_installer.py).
  !include "${REMOVAL}"

  ; Made on this PC by the build.
  Delete "$INSTDIR\app\ps2EntryRunner.exe" ; copied from kit\runner by mokbuild.py
  Delete "$INSTDIR\app\ps2EntryRunner.exe.tmp"
  Delete "$INSTDIR\app\ps2EntryRunner.renderers"
  Delete "$INSTDIR\app\ps2EntryRunner.renderers.tmp"
  Delete "$INSTDIR\app\mok_game.dll"
  Delete "$INSTDIR\app\mok_game.dll.tmp"
  Delete "$INSTDIR\app\mok_game.keep"
  Delete "$INSTDIR\app\shader_stamp.txt"
  Delete "$INSTDIR\app\launcher.ini.tmp"
  Delete "$INSTDIR\data\last_run.log"
  Delete "$INSTDIR\data\imgui.ini"
  ; Shaders the game prepares beside its exe.
  Delete "$INSTDIR\app\gs_gpu_raster_*.cso"
  Delete "$INSTDIR\app\gs_vk_pipelines.bin"
  Delete "$INSTDIR\app\vk_pipeline_cache.bin"
  Delete "$INSTDIR\app\mok_game.json"
  Delete "$INSTDIR\build.lock"
  RMDir /r "$INSTDIR\work"
  RMDir /r "$INSTDIR\update" ; of the launcher's updater
  RMDir /r "$INSTDIR\logs"
  Delete "$INSTDIR\data\original\SCUS_971.40"
  Delete "$INSTDIR\data\original\look\MarkOfKri_emblem.ico"
  Delete "$INSTDIR\data\original\look\MarkOfKri_emblem.ico.new"
  Delete "$INSTDIR\data\original\look\MarkOfKri.ico" ; made by the launcher from the player's disc image
  RMDir "$INSTDIR\data\original\look"

  ; Saves: the cards (mc0, mc1), their "formatted" markers and older copies (mc0_before_format_1, ...) belong together:
  ; a card without its marker looks unformatted to the game. All of them go, or none.
  ${If} $DeleteSaves == 1
    !insertmacro DeleteMatching "$INSTDIR\data\original" "mc*"
  ${EndIf}
  ${If} $DeleteSettings == 1
    Delete "$INSTDIR\app\launcher.ini"
    Delete "$INSTDIR\data\pc_settings.ini"
    Delete "$INSTDIR\data\pc_settings.ini.bak"
    RMDir /r "$INSTDIR\data\mods"
  ${EndIf}

  ; Crash reports: crash_log.txt and every file or folder in data\ whose name begins with "crash".
  ${If} $DeleteReports == 1
    !insertmacro DeleteMatching "$INSTDIR\data" "crash*"
  ${EndIf}

  ; Without /r a folder goes only when it is empty, so anything not named above stays.
  RMDir "$INSTDIR\data\original"
  RMDir "$INSTDIR\data"
  RMDir "$INSTDIR\app"
  Delete "$Menu\Mark of Kri.lnk"
  Delete "$Menu\Build or repair the game.lnk"
  Delete "$Menu\Uninstall.lnk"
  RMDir "$Menu"
  DeleteRegKey HKCU "$RegKey"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"
SectionEnd
