# Installs the Agent Resource Broker for the current user from the latest GitHub release, starts it, and checks it.
# Writes only what the broker's own installer writes: %LOCALAPPDATA%\Programs\AgentResourceBroker, the user PATH,
# and (with -Startup) the user's Start with Windows entry. No admin rights.
#   install.ps1 [-Startup] [-UseGh]
param(
	[switch]$Startup,	# also start the broker with Windows
	[switch]$UseGh		# download with the GitHub CLI (for a private repository)
)
$ErrorActionPreference = 'Stop'

$repo = 'thethiny/resource-lease-and-broker'
$asset = 'AgentResourceBroker-windows-x64.zip'
$installed = Join-Path $env:LOCALAPPDATA 'Programs\AgentResourceBroker'

if ([Environment]::OSVersion.Platform -ne 'Win32NT') { throw 'The broker runs on Windows only.' }

$work = Join-Path ([IO.Path]::GetTempPath()) ('AgentResourceBroker-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try
{
	$zip = Join-Path $work $asset
	if ($UseGh)
	{
		gh release download --repo $repo --pattern $asset --dir $work
		if ($LASTEXITCODE -ne 0) { throw "gh couldn't download $asset from $repo." }
	}
	else
	{
		Invoke-WebRequest -UseBasicParsing -Uri "https://github.com/$repo/releases/latest/download/$asset" -OutFile $zip
	}
	Expand-Archive -Path $zip -DestinationPath $work -Force
	$broker = Get-ChildItem -Path $work -Recurse -Filter 'AgentResourceBroker.exe' | Select-Object -First 1
	if (-not $broker) { throw "The download has no AgentResourceBroker.exe." }

	# The broker's own installer: copies both programs, adds the folder to the user PATH, sets Start with Windows
	# as asked, and starts the installed copy (an older running one is asked to exit first).
	$arguments = @('--install')
	if ($Startup) { $arguments += '--startup' }
	$process = Start-Process -FilePath $broker.FullName -ArgumentList $arguments -Wait -PassThru
	if ($process.ExitCode -ne 0) { throw "The installer failed (exit code $($process.ExitCode))." }
}
finally
{
	Remove-Item -Recurse -Force -Path $work -ErrorAction SilentlyContinue
}

# The installed copy starts in the background: wait until it answers.
$lease = Join-Path $installed 'AgentLease.exe'
for ($i = 0; $i -lt 20; $i++)
{
	& $lease status *> $null
	if ($LASTEXITCODE -eq 0) { Write-Output "Installed in $installed and running. Open a new terminal to use AgentLease from PATH."; exit 0 }
	Start-Sleep -Milliseconds 500
}
throw "Installed in $installed, but the broker didn't answer: start AgentResourceBroker.exe from there."
