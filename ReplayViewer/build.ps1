param(
    [string]$Configuration = 'Release',
    [string]$Platform = 'x86',
    [int]$Jobs = 6,
    [string]$Log
)
$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$install = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath
$msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
if (-not $msbuild) {
    throw 'No Visual Studio with MSBuild and the Desktop C++ workload was found.'
}
$toolset = Get-ChildItem (Join-Path $install 'MSBuild\Microsoft\VC\v*\Platforms\Win32\PlatformToolsets\v1*') -Directory | Sort-Object Name | Select-Object -Last 1 -ExpandProperty Name
$arguments = @(
    (Join-Path $PSScriptRoot '..\GuildWarsMapBrowser.sln'), '/nologo', '/m:1', '/v:minimal',
    "/p:Configuration=$Configuration", "/p:Platform=$Platform", "/p:PlatformToolset=$toolset",
    '/p:MultiProcessorCompilation=true', "/p:CL_MPCount=$Jobs"
)
if ($Log) {
    $arguments += "/flp:logfile=$Log;verbosity=normal;encoding=utf-8"
}
"MSBuild: $msbuild"
"Toolset: $toolset ($Configuration, $Platform)"
& $msbuild @arguments
exit $LASTEXITCODE
