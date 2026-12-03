; Build after compiling the x64 release executable, using Inno Setup 6.5+.
#ifndef ViewerExe
  #define ViewerExe AddBackslash(SourcePath) + "..\build\Release\IV-Lite.exe"
#endif
#ifndef AppVersion
  #define AppVersion GetStringFileInfo(ViewerExe, "ProductVersion")
#endif
#define ProgId "IV-Lite.Image"
#define Capabilities "Software\IV-Lite\Capabilities"
#define AppClass "Software\Classes\Applications\IV-Lite.exe"
; Keep this bit order in sync with the viewer's AssociationMask preference.
#dim Extensions[15] {".jpg", ".jpeg", ".jfif", ".png", ".gif", ".bmp", ".dib", ".tif", ".tiff", ".ico", ".wdp", ".jxr", ".webp", ".avif", ".avifs"}
#define Index

[Setup]
AppId=HughOzean.IV-Lite
SetupMutex=HughOzean.IV-Lite.Setup
AppName=IV-Lite
AppVersion={#AppVersion}
AppPublisher=HughOzean
AppPublisherURL=https://hughozean.github.io/IV-Lite/
VersionInfoVersion={#AppVersion}
VersionInfoDescription=IV-Lite Setup
DefaultDirName={localappdata}\Programs\IV-Lite
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.14393
DisableProgramGroupPage=yes
UninstallDisplayIcon={app}\IV-Lite.exe
SetupIconFile=..\assets\iv-lite.ico
WizardStyle=modern
Compression=lzma2
SolidCompression=yes
OutputDir=..\dist
OutputBaseFilename=IV-Lite-Setup
ChangesAssociations=yes

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "zh"; MessagesFile: "ChineseSimplified.isl"

[CustomMessages]
en.ApplicationDescription=View photos and animated images with IV-Lite.
zh.ApplicationDescription=使用 IV-Lite 浏览照片和动态图。
en.ImageType=IV-Lite image
zh.ImageType=IV-Lite 图像
en.LaunchViewer=Launch IV-Lite
zh.LaunchViewer=启动 IV-Lite
en.ChooseDefaults=Choose default image formats in Windows Settings
zh.ChooseDefaults=打开 Windows 默认应用设置，选择由 IV-Lite 打开的图片格式

[Files]
Source: "..\build\THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ViewerExe}"; DestDir: "{app}"; DestName: "IV-Lite.exe"; Flags: ignoreversion

[Icons]
Name: "{userprograms}\IV-Lite"; Filename: "{app}\IV-Lite.exe"; WorkingDir: "{app}"

[Registry]
Root: HKCU; Subkey: "Software\IV-Lite"; ValueType: string; ValueName: "InstallPath"; ValueData: "{app}"; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKCU; Subkey: "Software\RegisteredApplications"; ValueType: string; ValueName: "IV-Lite"; ValueData: "{#Capabilities}"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "{#Capabilities}"; ValueType: string; ValueName: "ApplicationName"; ValueData: "IV-Lite"; Flags: uninsdeletekey
Root: HKCU; Subkey: "{#Capabilities}"; ValueType: string; ValueName: "ApplicationDescription"; ValueData: "{cm:ApplicationDescription}"
Root: HKCU; Subkey: "{#Capabilities}"; ValueType: string; ValueName: "ApplicationIcon"; ValueData: """{app}\IV-Lite.exe"",0"
Root: HKCU; Subkey: "Software\Classes\{#ProgId}"; ValueType: string; ValueData: "{cm:ImageType}"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\{#ProgId}\DefaultIcon"; ValueType: string; ValueData: """{app}\IV-Lite.exe"",0"
Root: HKCU; Subkey: "Software\Classes\{#ProgId}\shell\open\command"; ValueType: string; ValueData: """{app}\IV-Lite.exe"" ""%1"""
Root: HKCU; Subkey: "{#AppClass}"; ValueType: string; ValueName: "FriendlyAppName"; ValueData: "IV-Lite"; Flags: uninsdeletekey
Root: HKCU; Subkey: "{#AppClass}\DefaultIcon"; ValueType: string; ValueData: """{app}\IV-Lite.exe"",0"
Root: HKCU; Subkey: "{#AppClass}\shell\open\command"; ValueType: string; ValueData: """{app}\IV-Lite.exe"" ""%1"""

#sub RegisterExtension
Root: HKCU; Subkey: "{#Capabilities}\FileAssociations"; ValueType: string; ValueName: "{#Extensions[Index]}"; ValueData: "{#ProgId}"; Check: AssociationSelected({#Index})
Root: HKCU; Subkey: "{#AppClass}\SupportedTypes"; ValueType: string; ValueName: "{#Extensions[Index]}"; ValueData: ""; Check: AssociationSelected({#Index})
Root: HKCU; Subkey: "Software\Classes\{#Extensions[Index]}\OpenWithProgids"; ValueType: string; ValueName: "{#ProgId}"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Check: AssociationSelected({#Index})
Root: HKCU; Subkey: "{#Capabilities}\FileAssociations"; ValueName: "{#Extensions[Index]}"; Flags: deletevalue dontcreatekey; Check: not AssociationSelected({#Index})
Root: HKCU; Subkey: "{#AppClass}\SupportedTypes"; ValueName: "{#Extensions[Index]}"; Flags: deletevalue dontcreatekey; Check: not AssociationSelected({#Index})
Root: HKCU; Subkey: "Software\Classes\{#Extensions[Index]}\OpenWithProgids"; ValueName: "{#ProgId}"; Flags: deletevalue dontcreatekey; Check: not AssociationSelected({#Index})
#endsub
#for {Index = 0; Index < DimOf(Extensions); Index++} RegisterExtension

[Run]
Filename: "{app}\IV-Lite.exe"; Flags: nowait skipifnotsilent; Check: IsViewerUpdate
Filename: "{app}\IV-Lite.exe"; Description: "{cm:LaunchViewer}"; Flags: postinstall nowait skipifsilent
Filename: "ms-settings:defaultapps"; Description: "{cm:ChooseDefaults}"; OnlyBelowVersion: 10.0.22000; Flags: shellexec postinstall unchecked nowait skipifsilent
Filename: "ms-settings:defaultapps?registeredAppUser=IV-Lite"; Description: "{cm:ChooseDefaults}"; MinVersion: 10.0.22000; Flags: shellexec postinstall unchecked nowait skipifsilent

[Code]
function IsViewerUpdate: Boolean;
begin
  Result := ExpandConstant('{param:IVLITEUPDATE|0}') = '1';
end;

function AssociationSelected(Index: Integer): Boolean;
var
  Mask: Cardinal;
begin
  if not RegQueryDWordValue(HKCU64, 'Software\IV-Lite', 'AssociationMask', Mask) then
    Mask := $7FFF;
  Result := (Mask and (1 shl Index)) <> 0;
end;

procedure RemoveOpenWith(const Extension: String);
var
  Key: String;
begin
  Key := 'Software\Classes\' + Extension + '\OpenWithProgids';
  RegDeleteValue(HKCU64, Key, '{#ProgId}');
  RegDeleteKeyIfEmpty(HKCU64, Key);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then begin
    { Settings can add formats that were unchecked when Setup recorded its uninstall log. }
#sub CleanOpenWith
    RemoveOpenWith('{#Extensions[Index]}');
#endsub
#for {Index = 0; Index < DimOf(Extensions); Index++} CleanOpenWith
  end;
end;
