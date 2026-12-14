<#
.SYNOPSIS
    Builds and publishes a Twisted Shaders release.

.DESCRIPTION
    Sets PLUGIN_RELEASE_VERSION, commits and tags ts-v<Version>, reconfigures so the build is
    stamped with that tag, runs the shipping build, and renames the AIO archive to
    dist\TwistedShaders-<Version>.7z. Unless -NoPublish, it then pushes the branch to the
    Twisted remote (and fast-forwards master), pushes the tag and creates the GitHub release with
    the archive. The "Twisted: Upload Release to Nexus" workflow uploads it to Nexus from there.

.EXAMPLE
    pwsh tools/twisted-release.ps1 -Version 1.0.0
    pwsh tools/twisted-release.ps1 -Version 1.0.1 -NotesFile notes.md
    pwsh tools/twisted-release.ps1 -Version 1.1.0 -NoPublish
#>
param(
	[Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version,
	[string]$NotesFile,
	[switch]$NoPublish,
	[string]$Remote = 'twisted',
	[string]$Repo = 'TwistedModding/Twisted-Shaders'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
$tag = "ts-v$Version"

function Invoke-Git {
	& git @args
	if ($LASTEXITCODE) { throw "git $($args -join ' ') failed" }
}

# Preconditions
if (git status --porcelain --untracked-files=no) { throw 'Commit or stash tracked changes first.' }
$branch = git branch --show-current
if (-not $branch) { throw 'Detached HEAD; check out the release branch.' }
Invoke-Git fetch $Remote --tags --quiet
if (git tag --list $tag) { throw "Tag $tag already exists." }
$previous = git tag --list 'ts-v*' --merged HEAD --sort=-v:refname | Select-Object -First 1
if (-not $NoPublish) {
	Invoke-Git merge-base --is-ancestor "$Remote/master" HEAD
	if (git rev-parse --verify --quiet "$Remote/$branch") { Invoke-Git merge-base --is-ancestor "$Remote/$branch" HEAD }
	gh auth status | Out-Null
	if ($LASTEXITCODE) { throw 'gh is not signed in.' }
}

# Version commit and tag
$cmake = Join-Path $root 'CMakeLists.txt'
$text = [IO.File]::ReadAllText($cmake)
$bumped = [regex]::Replace($text, 'set\(PLUGIN_RELEASE_VERSION "[^"]*"\)', "set(PLUGIN_RELEASE_VERSION `"$Version`")")
if ($bumped -eq $text -and $text -notmatch "PLUGIN_RELEASE_VERSION `"$Version`"") { throw 'PLUGIN_RELEASE_VERSION not found in CMakeLists.txt.' }
if ($bumped -ne $text) {
	[IO.File]::WriteAllText($cmake, $bumped)
	Invoke-Git add CMakeLists.txt
	Invoke-Git commit --quiet -m "chore(release): Twisted Shaders $Version"
}
Invoke-Git tag -a $tag -m "Twisted Shaders $Version"

try {
	# Configure again so BUILD_DESCRIBE picks up the tag, then build.
	$started = Get-Date
	cmake --preset ALL | Out-Null
	if ($LASTEXITCODE) { throw 'CMake configure failed.' }
	& (Join-Path $root 'BuildRelease.bat')
	if ($LASTEXITCODE) { throw "Build failed ($LASTEXITCODE)." }

	$header = Join-Path $root 'build\ALL\cmake\Plugin.h'
	if (-not (Select-String -Path $header -SimpleMatch "BUILD_DESCRIBE = `"$tag`"" -Quiet)) { throw "Build is not stamped $tag (see $header)." }
	$archive = Get-ChildItem (Join-Path $root 'dist') -Filter '*_AIO-*.7z' | Where-Object LastWriteTime -gt $started | Sort-Object LastWriteTime -Descending | Select-Object -First 1
	if (-not $archive) { throw 'The build produced no AIO archive.' }
	$package = Join-Path $root "dist\TwistedShaders-$Version.7z"
	Copy-Item $archive.FullName $package -Force
}
catch {
	Invoke-Git tag -d $tag | Out-Null
	throw
}
Write-Host "Built $package ($([math]::Round((Get-Item $package).Length / 1MB)) MiB)"

if ($NoPublish) {
	Write-Host "Not published. Tag $tag is local; delete it with 'git tag -d $tag' if you rebuild."
	return
}

# Release notes: the release branch's own commits since the previous release; upstream merges show as one line.
if (-not $NotesFile) {
	$notes = @("## Twisted Shaders $Version", '')
	if ($previous) {
		$notes += git log --first-parent --no-merges --format='%s' "$previous..HEAD" |
			Where-Object { $_ -match '^(feat|fix|perf)(\(.+\))?!?:' } |
			ForEach-Object { "- $_" }
		$merges = @(git log --first-parent --merges --format='%s' "$previous..HEAD" | Where-Object { $_ -match 'merge upstream' })
		if ($merges) { $notes += @('', "Includes $($merges.Count) Community Shaders update(s).") }
	}
	else {
		$notes += 'First Twisted Shaders release.'
	}
	$NotesFile = Join-Path $root "dist\TwistedShaders-$Version-notes.md"
	[IO.File]::WriteAllLines($NotesFile, [string[]]$notes)
}

Invoke-Git push $Remote "${branch}:$branch" "${branch}:master"
Invoke-Git push $Remote $tag
gh release create $tag $package --repo $Repo --title "Twisted Shaders $Version" --notes-file $NotesFile --verify-tag
if ($LASTEXITCODE) { throw 'gh release create failed.' }
Write-Host "Released $tag; the Nexus upload runs in GitHub Actions."
