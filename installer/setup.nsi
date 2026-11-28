; UTF-8
Unicode true
RequestExecutionLevel user
SetCompressor /SOLID lzma
!include "MUI2.nsh"
!include "LogicLib.nsh"

!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_ID}"
Name "EZ-GPT-SoVITS ${VERSION}"
OutFile "${SETUP_FILE}"
InstallDir "$LOCALAPPDATA\Programs\${PRODUCT_ID}"
InstallDirRegKey HKCU "${UNINSTALL_KEY}" "InstallLocation"
!define MUI_FINISHPAGE_RUN "$INSTDIR\bin\EZ-GPT-SoVITS.exe"
!define MUI_FINISHPAGE_RUN_TEXT "打开语音工作台"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Var UpdateLock
Var Stage
Var Previous

!macro LockInstallation
    System::Call 'kernel32::CreateMutexW(p0,i0,w "Local\${PRODUCT_ID}-updating") p.r0 ?e'
    Pop $1
    StrCpy $UpdateLock $0
    ${If} $UpdateLock = 0
    ${OrIf} $1 = 183
        MessageBox MB_OK|MB_ICONSTOP "另一个安装或卸载进程正在运行。" /SD IDOK
        SetErrorLevel 2
        Abort
    ${EndIf}
    System::Call 'kernel32::OpenMutexW(i 0x00100000,i0,w "Local\${PRODUCT_ID}-in-use") p.r0'
    ${If} $0 <> 0
        System::Call 'kernel32::CloseHandle(p r0)'
        MessageBox MB_OK|MB_ICONSTOP "请先关闭语音工作台和适配向导。" /SD IDOK
        SetErrorLevel 2
        Abort
    ${EndIf}
!macroend

Function .onInit
    SetShellVarContext current
    !insertmacro LockInstallation
FunctionEnd

Function un.onInit
    SetShellVarContext current
    !insertmacro LockInstallation
FunctionEnd

Section "安装程序"
    IfFileExists "$INSTDIR\bin\*.*" 0 owned
    IfFileExists "$INSTDIR\bin\installed-workspace.txt" 0 failed
    ClearErrors
    FileOpen $0 "$INSTDIR\bin\installed-workspace.txt" r
    IfErrors failed
    FileRead $0 $1
    FileClose $0
    StrCmp $1 "${PRODUCT_ID}$\r$\n" owned failed

    owned:
    System::Call 'kernel32::GetCurrentProcessId() i.r0'
    StrCpy $Stage "$INSTDIR\.install-$0"
    StrCpy $Previous "$INSTDIR\.previous-$0"
    IfFileExists "$Stage\*.*" failed
    IfFileExists "$Previous\*.*" failed
    ClearErrors
    SetOutPath "$Stage"
    File /r "${PAYLOAD}\*"
    IfErrors extractFailed
    FileOpen $0 "$Stage\installed-workspace.txt" w
    IfErrors extractFailed
    FileWrite $0 "${PRODUCT_ID}$\r$\n"
    FileClose $0
    IfErrors extractFailed
    SetOutPath "$INSTDIR"
    ClearErrors
    WriteUninstaller "$INSTDIR\Uninstall.exe"
    IfErrors extractFailed
    IfFileExists "$INSTDIR\bin\*.*" 0 publish
    Rename "$INSTDIR\bin" "$Previous"
    IfErrors extractFailed
    publish:
    ClearErrors
    Rename "$Stage" "$INSTDIR\bin"
    IfErrors publishFailed
    RMDir /r "$Previous"
    CreateDirectory "$SMPROGRAMS\${PRODUCT_ID}"
    SetOutPath "$INSTDIR\bin"
    CreateShortcut "$SMPROGRAMS\${PRODUCT_ID}\语音工作台.lnk" "$INSTDIR\bin\EZ-GPT-SoVITS.exe"
    CreateShortcut "$SMPROGRAMS\${PRODUCT_ID}\整合包适配向导.lnk" "$INSTDIR\bin\EZ-Compatibility-Wizard.exe"
    WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayName" "EZ-GPT-SoVITS"
    WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayVersion" "${VERSION}"
    WriteRegStr HKCU "${UNINSTALL_KEY}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayIcon" "$INSTDIR\bin\EZ-GPT-SoVITS.exe"
    WriteRegStr HKCU "${UNINSTALL_KEY}" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
    WriteRegStr HKCU "${UNINSTALL_KEY}" "QuietUninstallString" '$\"$INSTDIR\Uninstall.exe$\" /S'
    WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoModify" 1
    WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoRepair" 1
    StrCpy $0 $UpdateLock
    System::Call 'kernel32::CloseHandle(p r0)'
    Goto done

    publishFailed:
    IfFileExists "$Previous\*.*" 0 extractFailed
    Rename "$Previous" "$INSTDIR\bin"
    extractFailed:
    SetOutPath "$INSTDIR"
    RMDir /r "$Stage"
    failed:
    MessageBox MB_OK|MB_ICONSTOP "无法更新程序文件。请检查安装目录和剩余空间。" /SD IDOK
    SetErrorLevel 1
    Abort
    done:
SectionEnd

Section "Uninstall"
    ClearErrors
    FileOpen $0 "$INSTDIR\bin\installed-workspace.txt" r
    IfErrors failed
    FileRead $0 $1
    FileClose $0
    StrCmp $1 "${PRODUCT_ID}$\r$\n" 0 failed
    SetOutPath "$TEMP"
    ClearErrors
    RMDir /r "$INSTDIR\bin"
    IfErrors failed
    Delete "$SMPROGRAMS\${PRODUCT_ID}\语音工作台.lnk"
    Delete "$SMPROGRAMS\${PRODUCT_ID}\整合包适配向导.lnk"
    RMDir "$SMPROGRAMS\${PRODUCT_ID}"
    DeleteRegKey HKCU "${UNINSTALL_KEY}"
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"
    Goto done
    failed:
    MessageBox MB_OK|MB_ICONSTOP "无法移除安装目录中的程序文件。" /SD IDOK
    SetErrorLevel 1
    Abort
    done:
SectionEnd
