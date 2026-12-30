#!/usr/bin/env python3
"""Package editors/vscode as a VSIX for local installation.

Usage:
    python3 editors/vscode/scripts/build-vsix.py [-o OUT.vsix]
"""

from __future__ import annotations

import argparse
import json
import zipfile
from pathlib import Path
from xml.sax.saxutils import escape

EXT_DIR = Path(__file__).resolve().parents[1]


def content_types() -> str:
    return """<?xml version="1.0" encoding="utf-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
  <Default Extension=".vsixmanifest" ContentType="text/xml"/>
  <Default Extension=".json" ContentType="application/json"/>
  <Default Extension=".md" ContentType="text/markdown"/>
</Types>
"""


def manifest(pkg: dict) -> str:
    name = escape(pkg["name"])
    publisher = escape(pkg["publisher"])
    version = escape(pkg["version"])
    display = escape(pkg["displayName"])
    description = escape(pkg["description"])
    engine = escape(pkg["engines"]["vscode"])
    tags = ",".join(
        [pkg["name"], *pkg.get("keywords", []), "__web_extension"]
    )
    return f"""<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011" xmlns:d="http://schemas.microsoft.com/developer/vsx-schema-design/2011">
  <Metadata>
    <Identity Language="en-US" Id="{name}" Version="{version}" Publisher="{publisher}" />
    <DisplayName>{display}</DisplayName>
    <Description xml:space="preserve">{description}</Description>
    <Tags>{escape(tags)}</Tags>
    <Categories>Programming Languages</Categories>
    <GalleryFlags>Public</GalleryFlags>
    <Properties>
      <Property Id="Microsoft.VisualStudio.Code.Engine" Value="{engine}" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionDependencies" Value="" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionPack" Value="" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionKind" Value="ui,workspace,web" />
      <Property Id="Microsoft.VisualStudio.Code.LocalizedLanguages" Value="" />
      <Property Id="Microsoft.VisualStudio.Services.GitHubFlavoredMarkdown" Value="true" />
      <Property Id="Microsoft.VisualStudio.Services.Content.Pricing" Value="Free"/>
    </Properties>
  </Metadata>
  <Installation>
    <InstallationTarget Id="Microsoft.VisualStudio.Code"/>
  </Installation>
  <Dependencies/>
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true" />
    <Asset Type="Microsoft.VisualStudio.Services.Content.Details" Path="extension/README.md" Addressable="true" />
  </Assets>
</PackageManifest>
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="output .vsix path (default: editors/vscode/<name>-<version>.vsix)",
    )
    args = ap.parse_args()

    pkg = json.loads((EXT_DIR / "package.json").read_text())
    out = args.output or EXT_DIR / f"{pkg['name']}-{pkg['version']}.vsix"
    out.parent.mkdir(parents=True, exist_ok=True)

    extension_files = [
        "package.json",
        "language-configuration.json",
        "extension.js",
        "label-tokens.js",
        "nmerkar-data.json",
        "syntaxes/nmerkar.tmLanguage.json",
        "README.md",
    ]
    for rel in extension_files:
        if not (EXT_DIR / rel).is_file():
            raise SystemExit(f"missing extension file: {EXT_DIR / rel}")

    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", content_types())
        z.writestr("extension.vsixmanifest", manifest(pkg))
        for rel in extension_files:
            z.write(EXT_DIR / rel, f"extension/{rel}")
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
