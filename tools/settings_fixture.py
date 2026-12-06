"""Read and write portable XML settings for isolated regression executables."""

from xml.etree import ElementTree as ET


SETTINGS_NAME = "JarkViewer.db"


def write_settings(path, rect=(30, 30, 830, 630), **fields):
    root = ET.Element("JarkViewerSettings", version="1")
    window = dict(zip(("left", "top", "right", "bottom"), map(str, rect), strict=True))
    ET.SubElement(root, "window", window, showCmd="1")
    for name, value in fields.items():
        ET.SubElement(root, name, value=str(value).lower() if isinstance(value, bool) else str(value))
    tree = ET.ElementTree(root)
    ET.indent(tree)
    tree.write(path, encoding="utf-8", xml_declaration=True)


def read_settings(path):
    return ET.parse(path)
