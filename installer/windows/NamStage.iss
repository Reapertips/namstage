#ifndef AppVersion
  #define AppVersion "1.0.4"
#endif

[Setup]
AppId={{B7D2D6B4-5E29-4A9E-9F02-2C9E5A31E9A1}}
AppName=NamStage
AppVersion={#AppVersion}
AppPublisher=Reapertips
AppPublisherURL=https://reapertips.com
AppSupportURL=https://namstage.com
AppUpdatesURL=https://namstage.com/download
DefaultDirName={autopf}\NamStage
DefaultGroupName=NamStage
DisableProgramGroupPage=yes
PrivilegesRequired=admin
#if VER >= 0x06030000
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
#else
ArchitecturesAllowed=x64 arm64
ArchitecturesInstallIn64BitMode=x64 arm64
#endif
WizardStyle=modern
LicenseFile=..\..\EULA.txt
SetupIconFile=..\..\assets\AppIcon.ico
UninstallDisplayIcon={app}\NamStage.exe
Compression=lzma2/max
SolidCompression=yes
OutputDir=..\..\dist\windows
OutputBaseFilename=NamStage-Setup-{#AppVersion}-x64

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Types]
Name: "full"; Description: "Full installation (Standalone + VST3 + CLAP)"
Name: "custom"; Description: "Custom installation"; Flags: iscustom

[Components]
Name: "standalone"; Description: "NamStage Standalone App"; Types: full custom
Name: "vst3"; Description: "NamStage VST3 Plugin (64-bit)"; Types: full custom
Name: "clap"; Description: "NamStage CLAP Plugin (64-bit)"; Types: full custom

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut for NamStage"; GroupDescription: "Additional icons:"; Components: standalone

[Files]
Source: "..\..\dist\windows\NamStage.exe"; DestDir: "{app}"; Flags: ignoreversion; Components: standalone
Source: "..\..\dist\windows\namstage_vst3_scanner.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\docs\NamStage User Guide.pdf"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\EULA.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\THIRD_PARTY_NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\assets\ASSETS_LICENSES.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\dist\windows\NamStage.vst3\*"; DestDir: "{commoncf64}\VST3\NamStage.vst3"; Flags: ignoreversion recursesubdirs createallsubdirs; Components: vst3
Source: "..\..\dist\windows\NamStage.clap"; DestDir: "{commoncf64}\CLAP"; Flags: ignoreversion; Components: clap

[Icons]
Name: "{autoprograms}\NamStage"; Filename: "{app}\NamStage.exe"; Components: standalone
Name: "{autodesktop}\NamStage"; Filename: "{app}\NamStage.exe"; Tasks: desktopicon; Components: standalone

[Registry]
Root: HKCR; Subkey: "namstage"; ValueType: string; ValueName: ""; ValueData: "URL:NamStage Rig Link"; Flags: uninsdeletekey; Components: standalone
Root: HKCR; Subkey: "namstage"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""; Components: standalone
Root: HKCR; Subkey: "namstage\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: """{app}\NamStage.exe"",0"; Components: standalone
Root: HKCR; Subkey: "namstage\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\NamStage.exe"" ""%1"""; Components: standalone

[Run]
Filename: "{app}\NamStage.exe"; Description: "Launch NamStage"; Flags: nowait postinstall skipifsilent runasoriginaluser; Components: standalone
