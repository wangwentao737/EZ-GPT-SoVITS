param(
    [string]$Build = 'build/compatibility',
    [string]$Output = 'out/installer',
    [string]$MakeNsis = 'makensis.exe',
    [string]$Version,
    [ValidatePattern('^EZ-GPT-SoVITS(?:-[A-Za-z0-9-]{1,60})?$')]
    [string]$ProductId = 'EZ-GPT-SoVITS'
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
Push-Location -LiteralPath $root
try {
    if (-not $Version) {
        $definition = Select-String -LiteralPath 'CMakeLists.txt' -Pattern '^project\(EZ_GPT_SoVITS VERSION ([\d.]+) '
        $Version = $definition.Matches[0].Groups[1].Value
    }
    if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw 'Invalid version for the installer.' }
    $compiler = (Get-Command $MakeNsis -ErrorAction Stop).Source
    $out = [IO.Path]::GetFullPath($Output, $root)
    New-Item -ItemType Directory -Path $out -Force | Out-Null
    $payload = Join-Path $out ('.payload-' + [guid]::NewGuid().ToString('N'))
    try {
        cmake --install $Build --config Release --prefix $payload
        if ($LASTEXITCODE) { throw "Could not prepare installer payload ($LASTEXITCODE)." }
        $setup = Join-Path $out "$ProductId-$Version-Setup.exe"
        & $compiler '/INPUTCHARSET' 'UTF8' "/DPRODUCT_ID=$ProductId" "/DVERSION=$Version" "/DSETUP_FILE=$setup" "/DPAYLOAD=$payload" (Join-Path $PSScriptRoot 'setup.nsi')
        if ($LASTEXITCODE) { throw "Installer compilation failed ($LASTEXITCODE)." }
        Get-Item -LiteralPath $setup
    } finally {
        if (Test-Path -LiteralPath $payload -PathType Container) {
            $resolved = (Resolve-Path -LiteralPath $payload).Path
            if ([IO.Path]::GetDirectoryName($resolved) -eq $out -and [IO.Path]::GetFileName($resolved) -match '^\.payload-[a-f0-9]{32}$') {
                Remove-Item -LiteralPath $resolved -Recurse -Force
            }
        }
    }
} finally {
    Pop-Location
}
