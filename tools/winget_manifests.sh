#!/bin/sh
# Write the winget manifests for a Clay release (the three files a
# microsoft/winget-pkgs pull request adds):
#
#   tools/winget_manifests.sh VERSION SHA256SUMS OUTDIR
#
# SHA256SUMS is the file the release workflow attaches to each release. The
# files land in OUTDIR/manifests/m/MSeminatore/Clay/VERSION/, the path they
# take in winget-pkgs; `winget validate --manifest <that dir>` checks them and
# `winget install --manifest <that dir>` installs from them.
#
# The package is the release's Windows zip installed as a portable program.
# ArchiveBinariesDependOnPath puts the folder holding clay.exe on PATH instead
# of linking clay.exe from winget's shared Links folder: clay finds its bricks
# (lib\clay) next to the real clay.exe, so it must not run through a link.
set -eu
v=${1:?usage: tools/winget_manifests.sh VERSION SHA256SUMS OUTDIR}
sums=${2:?usage: tools/winget_manifests.sh VERSION SHA256SUMS OUTDIR}
out=${3:?usage: tools/winget_manifests.sh VERSION SHA256SUMS OUTDIR}

id=MSeminatore.Clay
schema=1.10.0
zip="clay-$v-windows-x86_64.zip"
sha=$(awk -v f="$zip" '$2 == f { print toupper($1) }' "$sums")
[ -n "$sha" ] || { echo "winget_manifests: no checksum for $zip in $sums" >&2; exit 1; }
repo=https://github.com/mseminatore/clay
dir="$out/manifests/m/MSeminatore/Clay/$v"
mkdir -p "$dir"

cat > "$dir/$id.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.version.$schema.schema.json

PackageIdentifier: $id
PackageVersion: $v
DefaultLocale: en-US
ManifestType: version
ManifestVersion: $schema
EOF

cat > "$dir/$id.installer.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.installer.$schema.schema.json

PackageIdentifier: $id
PackageVersion: $v
InstallerType: zip
NestedInstallerType: portable
NestedInstallerFiles:
- RelativeFilePath: clay-$v-windows-x86_64\\bin\\clay.exe
  PortableCommandAlias: clay
ArchiveBinariesDependOnPath: true
Commands:
- clay
Installers:
- Architecture: x64
  InstallerUrl: $repo/releases/download/v$v/$zip
  InstallerSha256: $sha
ManifestType: installer
ManifestVersion: $schema
EOF

cat > "$dir/$id.locale.en-US.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.defaultLocale.$schema.schema.json

PackageIdentifier: $id
PackageVersion: $v
PackageLocale: en-US
Publisher: Mark Seminatore
PublisherUrl: https://github.com/mseminatore
PublisherSupportUrl: $repo/issues
Author: Mark Seminatore
PackageName: Clay
PackageUrl: $repo
License: MIT
LicenseUrl: $repo/blob/main/LICENSE
Copyright: Copyright (c) 2026 Mark Seminatore
ShortDescription: A prototype-based, pure object-oriented programming language
Description: |-
  Clay is a prototype-based, pure object-oriented language: everything is an object, objects
  communicate by message sends, and new objects are made by cloning existing ones. Its syntax
  borrows from Smalltalk, Self, Io and Ruby. Programs run in an embedded bytecode VM, or compile
  to C for native executables (clay --compile, which needs Visual Studio's C compiler).
  Includes the standard library and the web bricks, and the bricks package manager.
Moniker: clay-lang
Tags:
- compiler
- language
- object-oriented
- programming-language
- prototype-based
- smalltalk
ReleaseNotesUrl: $repo/releases/tag/v$v
Documentations:
- DocumentLabel: Guide
  DocumentUrl: $repo/blob/main/docs/README.md
ManifestType: defaultLocale
ManifestVersion: $schema
EOF

echo "$dir"
