[Setup]
AppName=OBS AirPlay Receiver
; Keep in sync with project(VERSION) in CMakeLists.txt (SignPath enforces matching metadata)
AppVersion=2.3.0
VersionInfoVersion=2.3.0
VersionInfoProductName=OBS AirPlay Receiver
AppPublisher=aomkoyo
AppPublisherURL=https://github.com/aomkoyo/obs-airplay-receiver
DefaultDirName={commonappdata}\obs-studio\plugins\obs-airplay-receiver
DirExistsWarning=no
OutputDir=.
OutputBaseFilename=OBS-AirPlay-Receiver-Setup-v2.3.0
Compression=lzma2
SolidCompression=yes
PrivilegesRequired=admin
UninstallDisplayName=OBS AirPlay Receiver
WizardStyle=modern
DisableProgramGroupPage=yes

[Tasks]
Name: "bonjour"; Description: "Download and install Apple Bonjour from apple.com (required so Apple devices can find this receiver, about 2.7 MB)"; Check: not BonjourInstalled

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Files]
Source: "artifact\obs-airplay-receiver.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "artifact\libcrypto-*.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "artifact\avcodec-61.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "artifact\avutil-59.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "artifact\swscale-8.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "artifact\swresample-5.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "artifact\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Messages]
WelcomeLabel2=This will install the OBS AirPlay Receiver plugin.%n%nThis plugin lets you receive AirPlay screen mirroring from iPhone, iPad, and Mac directly as an OBS source.%n%nRequirements:%n- OBS Studio 30+%n- Apple Bonjour (setup can download and install it for you)
SelectDirLabel3=Select the OBS Studio plugins folder. The default should be correct for most installations.

[Code]
function FindOBSPluginDir: String;
var
  InstallPath: String;
begin
  // Try registry first
  if RegQueryStringValue(HKLM, 'SOFTWARE\OBS Studio', '', InstallPath) then
  begin
    Result := ExpandConstant('{commonappdata}') + '\obs-studio\plugins\obs-airplay-receiver';
    Exit;
  end;
  // Check common paths
  if DirExists(ExpandConstant('{commonpf}\obs-studio')) then
  begin
    Result := ExpandConstant('{commonappdata}') + '\obs-studio\plugins\obs-airplay-receiver';
    Exit;
  end;
  // Default
  Result := ExpandConstant('{commonappdata}') + '\obs-studio\plugins\obs-airplay-receiver';
end;

const
  // Apple's signed Bonjour Print Services 64-bit MSI. Hash pins the exact file.
  BonjourUrl = 'https://swcdn.apple.com/content/downloads/52/06/071-03198/djcqm50b49h4o03eetqwowrdpf4o9sx71z/Bonjour64.msi';
  BonjourSha256 = '46e31e284da64d6c2d366352b8a8abcf7db28d3e2a870d8fcf15c4a6fe0a6dd1';

var
  DownloadPage: TDownloadWizardPage;

function BonjourInstalled: Boolean;
begin
  Result := RegKeyExists(HKLM, 'SYSTEM\CurrentControlSet\Services\Bonjour Service');
end;

function BonjourDownloaded: Boolean;
begin
  Result := FileExists(ExpandConstant('{tmp}\Bonjour64.msi'));
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if (CurPageID <> wpReady) or not WizardIsTaskSelected('bonjour') then
    Exit;
  DownloadPage.Clear;
  DownloadPage.Add(BonjourUrl, 'Bonjour64.msi', BonjourSha256);
  DownloadPage.Show;
  try
    try
      DownloadPage.Download;
    except
      // Plugin still installs; the user can install Bonjour manually later.
      SuppressibleMsgBox('Could not download Apple Bonjour: ' + GetExceptionMessage + #13#10#13#10 +
        'The plugin will still be installed. Install Bonjour manually from:' + #13#10 + BonjourUrl,
        mbError, MB_OK, IDOK);
    end;
  finally
    DownloadPage.Hide;
  end;
end;

procedure InitializeWizard;
begin
  WizardForm.DirEdit.Text := FindOBSPluginDir;
  DownloadPage := CreateDownloadPage(SetupMessage(msgWizardPreparing), 'Downloading Apple Bonjour...', nil);
end;

[Run]
Filename: "msiexec.exe"; Parameters: "/i ""{tmp}\Bonjour64.msi"" /qn /norestart"; StatusMsg: "Installing Apple Bonjour..."; Tasks: bonjour; Check: BonjourDownloaded
; AirPlay audio arrives as inbound UDP; open the plugin's fixed ports
Filename: "netsh"; Parameters: "advfirewall firewall add rule name=""OBS AirPlay Receiver (UDP)"" dir=in action=allow protocol=UDP localport=6000-6001,7011"; Flags: runhidden
Filename: "netsh"; Parameters: "advfirewall firewall add rule name=""OBS AirPlay Receiver (TCP)"" dir=in action=allow protocol=TCP localport=7000,7100"; Flags: runhidden

[UninstallRun]
Filename: "netsh"; Parameters: "advfirewall firewall delete rule name=""OBS AirPlay Receiver (UDP)"""; Flags: runhidden; RunOnceId: "DelFwUdp"
Filename: "netsh"; Parameters: "advfirewall firewall delete rule name=""OBS AirPlay Receiver (TCP)"""; Flags: runhidden; RunOnceId: "DelFwTcp"

[UninstallDelete]
Type: filesandordirs; Name: "{app}"
