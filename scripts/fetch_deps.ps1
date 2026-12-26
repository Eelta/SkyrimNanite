$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
$ThirdParty = Join-Path $RepoRoot 'third_party'
New-Item -ItemType Directory -Force -Path $ThirdParty | Out-Null

$Deps = @(
    @{ Name = 'meshoptimizer'; Url = 'https://github.com/zeux/meshoptimizer.git' },
    @{ Name = 'nifly';         Url = 'https://github.com/ousnius/nifly.git' },
    @{ Name = 'lz4';           Url = 'https://github.com/lz4/lz4.git' },
    @{ Name = 'miniz';         Url = 'https://github.com/richgel999/miniz.git' }
)

foreach ($dep in $Deps) {
    $dest = Join-Path $ThirdParty $dep.Name
    if (Test-Path $dest) {
        Write-Host "[skip] $($dep.Name) already present at $dest"
    } else {
        Write-Host "[clone] $($dep.Name) from $($dep.Url)"
        git clone --depth 1 $dep.Url $dest
    }
}
