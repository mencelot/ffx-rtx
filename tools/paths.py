"""Default locations, resolved relative to this folder: <game>/ffx-rtx/tools/paths.py"""
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
PROJECT = TOOLS.parent                      # <game>/ffx-rtx
GAME = PROJECT.parent                       # game install root
FFX_VBF = GAME / "data" / "FFX_Data.vbf"
FFX_EXE = GAME / "FFX.exe"
RECON = PROJECT / "recon"
SHADERS_OUT = RECON / "shaders"
