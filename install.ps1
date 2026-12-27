# Installs the latest release of git-dig on Windows, from PowerShell:
#
#   irm https://raw.githubusercontent.com/MoAz06/git-dig/main/install.ps1 | iex
#
# The program goes to %LOCALAPPDATA%\Programs\git-dig, and that folder is added to your PATH.
# Set $env:GIT_DIG_FOLDER to use another one.
& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'  # the bar makes a download many times slower

    $url = $env:GIT_DIG_URL
    if (-not $url) { $url = 'https://github.com/MoAz06/git-dig/releases/latest/download/git-dig-windows-x86_64.zip' }
    $folder = $env:GIT_DIG_FOLDER
    if (-not $folder) { $folder = "$env:LOCALAPPDATA\Programs\git-dig" }
    $tmp = Join-Path ([IO.Path]::GetTempPath()) ([Guid]::NewGuid())
    New-Item -ItemType Directory $tmp | Out-Null
    try {
        Invoke-WebRequest -UseBasicParsing $url -OutFile "$tmp\release.zip"
        Invoke-WebRequest -UseBasicParsing "$url.sha256" -OutFile "$tmp\sha256"
        # This catches a download that was cut off. It does not prove who made the release.
        if ((Get-FileHash "$tmp\release.zip").Hash -ne (Get-Content "$tmp\sha256").Trim()) {
            throw 'The download does not match its checksum. Try again.'
        }
        Expand-Archive "$tmp\release.zip" $tmp
        New-Item -ItemType Directory -Force $folder | Out-Null
        Copy-Item "$tmp\git-dig-windows-x86_64\*" $folder -Force
    } finally {
        Remove-Item -Recurse -Force $tmp
    }
    Write-Host "Installed $(& "$folder\git-dig.exe" --version) in $folder"

    # Not with SetEnvironmentVariable, which would replace every %NAME% that is in your PATH.
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Environment', $true)
    $path = $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
    if (($path -split ';') -notcontains $folder) {
        $key.SetValue('Path', "$path;$folder".TrimStart(';'), 'ExpandString')
        # This does tell the other programs that something changed.
        [Environment]::SetEnvironmentVariable('GIT_DIG_INSTALLED', $null, 'User')
    }
    if (($env:Path -split ';') -notcontains $folder) { $env:Path += ";$folder" }
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Write-Host 'It needs git: winget install Git.Git' }
}
