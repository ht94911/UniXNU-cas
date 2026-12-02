"""Read install metadata from a ZIP64-capable IPA without extracting it."""
import plistlib
import re
from zipfile import ZipFile


BLOCK_BYTES = 4096


def inspect_ipa(source):
    with ZipFile(source, allowZip64=True) as archive:
        entries = archive.infolist()
        bundles = [item for item in entries
                   if re.fullmatch(r"Payload/[^/]+\.app/Info\.plist", item.filename)]
        if len(bundles) != 1:
            raise ValueError("Expected one application bundle in the IPA")
        with archive.open(bundles[0]) as plist:
            info = plistlib.load(plist)
        identifier = info.get("CFBundleIdentifier")
        version = info.get("CFBundleShortVersionString") or info.get("CFBundleVersion")
        if not isinstance(identifier, str) or not re.fullmatch(r"[A-Za-z0-9.-]+", identifier):
            raise ValueError("The IPA bundle identifier is missing or invalid")
        if not isinstance(version, str) or not version:
            raise ValueError("The IPA bundle version is missing")
        expanded = sum(item.file_size for item in entries)
        # Estimate the extraction allocation, including one metadata block per entry.
        extraction_bytes = sum((1 + (item.file_size + BLOCK_BYTES - 1) // BLOCK_BYTES) * BLOCK_BYTES
                               for item in entries)
        return dict(identifier=identifier, version=version, build=info.get("CFBundleVersion"),
                    expanded_bytes=expanded, extraction_bytes=extraction_bytes)
