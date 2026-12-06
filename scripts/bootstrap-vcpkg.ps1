#!/usr/bin/env pwsh

$ErrorActionPreference = "Stop"

$repositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$vcpkgRoot = Join-Path $repositoryRoot ".tools\vcpkg"
$baseline = "d7174ea7ca8398c3aa270ce7d8e48470913fd71b"

if (-not (Test-Path (Join-Path $vcpkgRoot ".git"))) {
    if (Test-Path $vcpkgRoot) {
        throw "The local vcpkg path exists but is not a Git checkout: $vcpkgRoot"
    }

    git clone --depth 1 --filter=blob:none --no-checkout https://github.com/microsoft/vcpkg.git $vcpkgRoot
    if ($LASTEXITCODE -ne 0) {
        throw "Could not clone the vcpkg repository."
    }
}

git -C $vcpkgRoot fetch --depth 1 origin $baseline
if ($LASTEXITCODE -ne 0) {
    throw "Could not fetch pinned vcpkg baseline $baseline."
}

git -C $vcpkgRoot checkout --detach $baseline
if ($LASTEXITCODE -ne 0) {
    throw "Could not check out pinned vcpkg baseline $baseline."
}

& (Join-Path $vcpkgRoot "bootstrap-vcpkg.bat") -disableMetrics
if ($LASTEXITCODE -ne 0) {
    throw "Could not bootstrap the repository-local vcpkg executable."
}

Write-Host "Repository-local vcpkg is ready at $vcpkgRoot"
