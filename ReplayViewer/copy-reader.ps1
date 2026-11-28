param(
    [Parameter(Mandatory)][string]$Toolbox,
    [switch]$Check
)
$ErrorActionPreference = 'Stop'
$commit = 'a1750991df9aa6435ede3d0cc288ca4261f50076'
$copies = [ordered]@{
    'LICENSE'                                    = 'LICENSE'
    'GWToolboxdll/Utils/Replay/ReplayFile.h'     = 'Utils/Replay/ReplayFile.h'
    'GWToolboxdll/Utils/Replay/ReplayFile.cpp'   = 'Utils/Replay/ReplayFile.cpp'
    'GWToolboxdll/Utils/Replay/ReplayMessages.h' = 'Utils/Replay/ReplayMessages.h'
    'GWToolboxdll/Utils/Replay/ReplayState.h'    = 'Utils/Replay/ReplayState.h'
    'GWToolboxdll/Utils/Replay/ReplayState.cpp'  = 'Utils/Replay/ReplayState.cpp'
}
$different = 0
"GWToolbox++ commit $commit"
foreach ($source in $copies.Keys) {
    $copy = Join-Path $PSScriptRoot (Join-Path 'Toolbox' $copies[$source])
    $theirs = git -C $Toolbox rev-parse "${commit}:$source"
    if ($LASTEXITCODE) {
        throw "$source is not in commit $commit of $Toolbox."
    }
    if (-not $Check) {
        New-Item -ItemType Directory -Force (Split-Path $copy) | Out-Null
        Start-Process git -ArgumentList @('-C', "`"$Toolbox`"", 'cat-file', 'blob', $theirs) -RedirectStandardOutput $copy -NoNewWindow -Wait
    }
    # Both repositories store text with LF and a checkout may write CRLF: git's blob id compares what is stored.
    $ours = git -C $PSScriptRoot hash-object -- $copy
    $equal = $theirs -eq $ours
    if (-not $equal) {
        $different++
    }
    '{0}  {1}  {2}  {3}' -f $theirs, $ours, $(if ($equal) { 'equal' } else { 'DIFFERENT' }), $copies[$source]
}
exit $different
