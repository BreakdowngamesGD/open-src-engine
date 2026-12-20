import argparse
import json
import os
import re
import subprocess
from pathlib import Path
from google import genai
from google.genai import types

ROOT = Path(__file__).resolve().parent
ALLOW_PREFIXES = ("engine/", "materialsystem/", "public/", "common/", "tier0/", "tier1/", "tier2/")
BLOCK_SUBSTRINGS = ("dx9sdk/include", "windows kits", "external/")

ERROR_RE = re.compile(
    r"^(?P<file>[A-Za-z]:\\[^(\r\n]+|[^(\r\n]+\.(?:cpp|c|h|hpp|inl))\((?P<line>\d+)\)\s*:\s*(?:error|fatal error)\s+(?P<code>[A-Z0-9]+):\s*(?P<msg>.*)$"
)

def run_cmd(cmd: str) -> tuple[int, str]:
    proc = subprocess.run(cmd, cwd=ROOT, shell=True, text=True, capture_output=True)
    return proc.returncode, (proc.stdout or "") + (proc.stderr or "")

def parse_errors(log_text: str) -> list[dict]:
    hits = []
    seen = set()
    for line in log_text.splitlines():
        m = ERROR_RE.match(line.strip())
        if not m:
            continue
        raw_file = m.group("file")
        line_no = int(m.group("line"))
        code = m.group("code")
        msg = m.group("msg").strip()
        key = (raw_file.lower(), line_no, code)
        if key in seen:
            continue
        seen.add(key)
        hits.append({"file": raw_file, "line": line_no, "code": code, "msg": msg})
    return hits

def read_context(raw_file: str, line_no: int, radius: int = 25) -> str:
    p = Path(raw_file)
    if not p.is_absolute():
        p = ROOT / p
    try:
        p_res = p.resolve()
        p_res.relative_to(ROOT)
    except Exception:
        return f"[outside repo, not inlined: {raw_file}:{line_no}]"
    if not p_res.exists():
        return f"[missing file: {p_res}]"
    lines = p_res.read_text(encoding="utf-8", errors="replace").splitlines()
    start = max(0, line_no - radius - 1)
    end = min(len(lines), line_no + radius)
    rel = p_res.relative_to(ROOT).as_posix()
    snippet = "\n".join(f"{i+1}: {lines[i]}" for i in range(start, end))
    return f"--- {rel} (around line {line_no}) ---\n{snippet}"

def call_gemini(model: str, prompt: str) -> dict:
    api_key = os.environ.get("GEMINI_API_KEY")
    if not api_key:
        raise RuntimeError("GEMINI_API_KEY is not set in the environment.")
    client = genai.Client(api_key=api_key)
    schema = types.Schema(
        type=types.Type.OBJECT,
        properties={
            "done": types.Schema(type=types.Type.BOOLEAN),
            "reason": types.Schema(type=types.Type.STRING),
            "edits": types.Schema(
                type=types.Type.ARRAY,
                items=types.Schema(
                    type=types.Type.OBJECT,
                    properties={
                        "path": types.Schema(type=types.Type.STRING),
                        "search": types.Schema(type=types.Type.STRING),
                        "replace": types.Schema(type=types.Type.STRING),
                    },
                    required=["path", "search", "replace"],
                ),
            ),
        },
        required=["done", "reason", "edits"],
    )
    resp = client.models.generate_content(
        model=model,
        contents=prompt,
        config=types.GenerateContentConfig(
            response_mime_type="application/json",
            response_schema=schema,
            temperature=0.1,
        ),
    )
    return json.loads(resp.text)

def apply_edits(edits: list[dict], dry_run: bool = False) -> list[str]:
    applied = []
    for edit in edits:
        rel = edit["path"].replace("\\", "/").lstrip("./")
        low = rel.lower()
        if any(b in low for b in BLOCK_SUBSTRINGS) or not rel.startswith(ALLOW_PREFIXES):
            raise ValueError(f"Refused edit outside allowlist: {rel}")
        target = ROOT / rel
        if not target.exists():
            raise FileNotFoundError(f"Target does not exist: {rel}")
        content = target.read_text(encoding="utf-8", errors="replace")
        search = edit["search"]
        count = content.count(search)
        if count != 1:
            raise RuntimeError(f"Search block matched {count} times in {rel}; skipping.")
        updated = content.replace(search, edit["replace"], 1)
        if not dry_run:
            target.write_text(updated, encoding="utf-8")
        applied.append(rel)
    return applied

def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--target", default="engine", help="Waf target to build")
    parser.add_argument("--max-iters", type=int, default=5)
    parser.add_argument("--model", default="gemini-2.5-pro")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    # Ensure a clean rollback point before loop starts
    rc_git, _ = run_cmd("git rev-parse --is-inside-work-tree")
    if rc_git == 0:
        run_cmd("git add -A && git stash push -u -m fix_py_baseline --keep-index")

    prev_sig = None
    for i in range(1, args.max_iters + 1):
        build_cmd = f".\\waf.bat build --targets={args.target}"
        rc, log = run_cmd(build_cmd)
        log_path = ROOT / f"fix_{args.target}_iter{i}.log"
        log_path.write_text(log, encoding="utf-8", errors="replace")

        errors = parse_errors(log)
        if rc == 0 and not errors:
            print(f"[iter {i}] SUCCESS: {args.target} built cleanly.")
            return

        if not errors:
            tail = "\n".join(log.splitlines()[-25:])
            print(f"[iter {i}] Build failed (rc={rc}) with no parsed C/LNK errors:\n{tail}")
            return

        sig = tuple((e["file"].lower(), e["line"], e["code"]) for e in errors[:5])
        if sig == prev_sig:
            print(f"[iter {i}] Same top error signature repeated; stopping to avoid thrashing.")
            return
        prev_sig = sig

        contexts = "\n\n".join(read_context(e["file"], e["line"]) for e in errors[:4])
        err_summary = "\n".join(f"{e['file']}({e['line']}): {e['code']}: {e['msg']}" for e in errors[:15])
        prompt = (
            "You are repairing an MSVC + Waf build of a Source Engine fork.\n"
            "Rules:\n"
            "1. NEVER edit dx9sdk/include or Windows Kits headers.\n"
            "2. Prefer include-order or targeted #ifdef guards in repo .cpp/.h files.\n"
            "3. Every edit's `search` must be an exact, unique substring of the file.\n"
            "4. Set `done: true` only if no edits are needed.\n\n"
            f"Errors:\n{err_summary}\n\nContext:\n{contexts}\n"
        )

        plan = call_gemini(args.model, prompt)
        print(f"[iter {i}] Model reason: {plan.get('reason')}")
        if plan.get("done"):
            print("[iter {i}] Model marked done; re-checking build.")
            continue

        changed = apply_edits(plan.get("edits", []), dry_run=args.dry_run)
        print(f"[iter {i}] {'Would patch' if args.dry_run else 'Patched'}: {', '.join(changed)}")

    print(f"Reached max iterations ({args.max_iters}) without a clean build.")

if __name__ == "__main__":
    main()