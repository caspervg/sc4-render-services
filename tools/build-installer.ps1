# Builds the Windows installer with NSIS. The release build runs it, and the signing job runs it again with
# -Sign, so that the installer carries the signed DLL.
param(
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$Dll,
    [Parameter(Mandatory)][string]$Out,
    [switch]$Sign
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$root = Split-Path $PSScriptRoot
$temp = [IO.Path]::GetTempPath()

# NSIS 3.11, pinned by hash, run from its zip without installing.
$nsisZip = Join-Path $temp 'nsis-3.11.zip'
curl.exe -sSfL -o $nsisZip 'https://downloads.sourceforge.net/project/nsis/NSIS%203/3.11/nsis-3.11.zip'
if ((Get-FileHash -Algorithm SHA256 $nsisZip).Hash -ne 'C7D27F780DDB6CFFB4730138CD1591E841F4B7EDB155856901CDF5F214394FA1') {
    throw 'nsis-3.11.zip does not match its pinned SHA-256'
}
Expand-Archive $nsisZip -DestinationPath $temp -Force

# makensis changes to the script folder, so every path is absolute.
$installer = Join-Path (Resolve-Path $Out).Path "SC4RenderServices-$Version-Setup.exe"
$defines = @(
    "/DAPP_VERSION=$Version"
    "/DINSTALLER_OUTPUT=$installer"
    "/DRENDER_SERVICES_DLL_PATH=$((Resolve-Path $Dll).Path)"
    "/DRENDER_SERVICES_INI_PATH=$(Join-Path $root 'SC4RenderServices.ini')"
)
if ($Sign) { $defines += '/DSIGN' }
& (Join-Path $temp 'nsis-3.11\makensis.exe') @defines (Join-Path $root 'dist\SC4RenderServicesInstaller.nsi')
