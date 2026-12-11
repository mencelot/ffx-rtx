"""Keep host/ free of old crash files: called by show.py / live.py before a run.
GPU crash dumps (*.nv-gpudmp), Remix crash state records (*_gpucrash_state.*) and shader debug info (shaderDebugInfo/*.nvdbg)
are MOVED (never deleted) to runs/crashes/<time of the newest dump>/, together with a COPY of the logs of the run that
produced them (ffxhost-live.log / .out, ffxhost.log, rtx-remix/logs/remix-dxvk.log), which the next run overwrites.
    python crashfiles.py        -> archive now, print what moved"""
import datetime, glob, os, shutil
import paths
HOST = paths.PROJECT / "host"

def archive():
    dumps = glob.glob(str(HOST / "*.nv-gpudmp")) + glob.glob(str(HOST / "*_gpucrash_state.*"))
    if not dumps: return None
    stamp = datetime.datetime.fromtimestamp(max(os.path.getmtime(f) for f in dumps)).strftime("%Y%m%d-%H%M%S")
    dest = paths.PROJECT / "runs" / "crashes" / stamp
    (dest / "shaderDebugInfo").mkdir(parents=True, exist_ok=True)
    moved = 0
    for f in dumps: shutil.move(f, str(dest / os.path.basename(f))); moved += 1
    for f in glob.glob(str(HOST / "shaderDebugInfo" / "*.nvdbg")): shutil.move(f, str(dest / "shaderDebugInfo" / os.path.basename(f))); moved += 1
    for rel in ("ffxhost-live.log", "ffxhost-live.out", "ffxhost.log", os.path.join("rtx-remix", "logs", "remix-dxvk.log")):
        src = HOST / rel
        if src.exists(): shutil.copy2(str(src), str(dest / os.path.basename(rel)))
    print(f"crashfiles: {moved} crash files of earlier runs moved to {dest}", flush=True)
    return dest

if __name__ == "__main__":
    if archive() is None: print("crashfiles: nothing to archive")
