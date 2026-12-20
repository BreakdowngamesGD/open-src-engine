from pathlib import Path
import shutil

BUILD_DIR = Path(r"D:\SourceWorkspace\engine-core\build")
RUNTIME_BIN = Path(r"D:\SourceWorkspace\runtime\bin")

ENGINE_DLLS = [
    r"datacache\datacache.dll",
    r"engine\engine.dll",
    r"engine\voice_codecs\minimp3\vaudio_minimp3.dll",
    r"filesystem\filesystem_stdio.dll",
    r"gameui\GameUI.dll",
    r"inputsystem\inputsystem.dll",
    r"launcher\launcher.dll",
    r"materialsystem\materialsystem.dll",
    r"materialsystem\shaderapidx9\shaderapidx9.dll",
    r"materialsystem\stdshaders\stdshader_dx9.dll",
    r"scenefilecache\scenefilecache.dll",
    r"serverbrowser\ServerBrowser.dll",
    r"soundemittersystem\soundemittersystem.dll",
    r"studiorender\studiorender.dll",
    r"tier0\tier0.dll",
    r"unicode\unicode.dll",
    r"utils\vtex\vtex_dll.dll",
    r"vgui2\src\vgui2.dll",
    r"vguimatsurface\vguimatsurface.dll",
    r"video\video_services.dll",
    r"vphysics\vphysics.dll",
    r"vstdlib\vstdlib.dll",
]

INCLUDE_PDB = True


def main() -> None:
    RUNTIME_BIN.mkdir(parents=True, exist_ok=True)
    copied = 0

    for rel in ENGINE_DLLS:
        src_dll = BUILD_DIR / rel
        if not src_dll.exists():
            print(f"MISSING: {src_dll}")
            continue

        dst_dll = RUNTIME_BIN / src_dll.name
        shutil.copy2(src_dll, dst_dll)
        print(f"Copied: {src_dll.name}")
        copied += 1

        if INCLUDE_PDB:
            src_pdb = src_dll.with_suffix(".pdb")
            if src_pdb.exists():
                shutil.copy2(src_pdb, RUNTIME_BIN / src_pdb.name)
                print(f"Copied: {src_pdb.name}")
                copied += 1

    print(f"Done ({copied} files synced to {RUNTIME_BIN}).")


if __name__ == "__main__":
    main()