#!/usr/bin/env pwsh
<#
.SYNOPSIS
  Create a BFWM release: bumps the version with git-cliff, creates an annotated
  tag, and pushes it. The tag push triggers .github/workflows/release.yml.
.DESCRIPTION
  Git-cliff reads tags but cannot create them. This script closes the gap:
  it asks git-cliff for the next version, previews the commits, and — after
  confirmation — creates and pushes the tag.
.PARAMETER Release
  Actually create the tag and push. Without this flag the script just
  previews (dry run).
.PARAMETER Yes
  Skip the confirmation prompt (only meaningful with -Release).
#>
param(
  [switch]$Release,
  [switch]$Yes
)

$ErrorActionPreference = "Stop"

function Die($msg) {
  Write-Host "`n✖ $msg`n" -ForegroundColor Red
  exit 1
}

# ---- checks ----

$branch = git rev-parse --abbrev-ref HEAD
if ($branch -ne "main") {
  Die "Releases must be tagged from main (currently on '$branch')."
}
$dirty = git status --porcelain
if ($dirty) {
  Die "Working tree is not clean. Commit or stash first.`n$dirty"
}

$cliff = Get-Command "git-cliff" -ErrorAction SilentlyContinue
if (-not $cliff) {
  Die "git-cliff not found. Install: scoop install git-cliff"
}

git fetch --tags --quiet origin 2>$null
if ($LASTEXITCODE -ne 0) {
  Write-Warning "Could not fetch tags from origin; using local tags."
}

$version = & git-cliff --bumped-version 2>$null
if (-not $version) {
  $version = "v0.1.0"
}
if ($version -notmatch '^v\d+\.\d+\.\d+') {
  Die "git-cliff returned an unexpected version: '$version'"
}

$tagExists = git rev-parse --verify --quiet "refs/tags/$version" 2>$null
if ($LASTEXITCODE -eq 0) {
  Die "Tag $version already exists."
}

$head = git rev-parse --short HEAD
$notes = & git-cliff --unreleased --strip header 2>$null
if (-not $notes) {
  $notes = & git-cliff --strip header 2>$null
}

# ---- preview ----

Write-Host "`n  Release $version  (from $head on $branch)`n" -ForegroundColor White
if ($notes) {
  $notes -split "`r`n|`n" | ForEach-Object { Write-Host "  $_" }
} else {
  Write-Host "  (no commits since the last tag)"
}
Write-Host "`n  This creates an annotated tag and pushes it. The tag push triggers" -ForegroundColor DarkGray
Write-Host "  .github/workflows/release.yml.`n" -ForegroundColor DarkGray

if (-not $Release) {
  Write-Host "DRY RUN — pass -Release to tag and push.`n" -ForegroundColor Cyan
  exit 0
}

# ---- confirm ----

$proceed = $Yes
if (-not $Yes) {
  $answer = (Read-Host "  Tag and push $version? [y/N]").Trim().ToLower()
  $proceed = $answer -eq "y" -or $answer -eq "yes"
}
if (-not $proceed) {
  Write-Host "`n  Aborted. Nothing was changed.`n"
  exit 0
}

# ---- tag + push ----

Write-Host ""
git tag -a $version -m $version
Write-Host "  ✔ created tag $version" -ForegroundColor Green

git push origin $version
Write-Host "  ✔ pushed $version to origin" -ForegroundColor Green

$remote = git remote get-url origin
$repo = ($remote -replace '.*github\.com[:/]','') -replace '\.git$',''
Write-Host "`n  Done. Watch the workflow:" -ForegroundColor Green
Write-Host "  https://github.com/${repo}/actions" -ForegroundColor DarkGray
Write-Host ""