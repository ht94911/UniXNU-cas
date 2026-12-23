#!/usr/bin/env python3
"""Verify WeatherKit Mescal sync hook and weather process isolation under ASan/UBSan."""
from pathlib import Path
import argparse, json, platform, re, subprocess

ROOT = Path(__file__).resolve().parents[1]
SRC_FILE = ROOT / "userland" / "libNezhaStore27.m"

def extract_fn(src: str, name: str) -> str:
    m = re.search(rf'(static\s+(?:inline\s+)?[^\n;]*?\n{re.escape(name)}\s*\([^)]*\)\s*\{{)', src)
    assert m, f"function {name} not found"
    start = m.start(1)
    depth = 0
    i = m.end(1) - 1
    while i < len(src):
        if src[i] == "{": depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[start:i + 1]
        i += 1
    raise RuntimeError(f"unterminated function {name}")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, required=True)
    args = ap.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    src = SRC_FILE.read_text(encoding="utf-8")

    assert '"signatureFromData:type:bag:error:"' in src, "missing sync AMSMescal hook"
    assert 'g_is_weather_mescal = rw_proc_is_weather_mescal(g_proc);' in src, "missing g_is_weather_mescal flag init"
    assert 'g_is_fp_guard_only || g_is_weather_mescal);' in src, "missing g_needs_fp_ipc_guard inclusion"
    assert 'if (g_is_weather_mescal)' in src, "missing lightweight constructor/hook guard"

    extracted = "\n\n".join([
        extract_fn(src, "rw_proc_is_weather_mescal"),
        extract_fn(src, "rw_weather_mescal_image_wants_rehook"),
    ])

    c_test = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

{extracted}

int main(void) {{
    assert(rw_proc_is_weather_mescal("com.apple.weatherkit.authservice"));
    assert(rw_proc_is_weather_mescal("weatherd"));
    assert(rw_proc_is_weather_mescal("Weather"));
    assert(rw_proc_is_weather_mescal("WeatherWidget"));

    assert(!rw_proc_is_weather_mescal(NULL));
    assert(!rw_proc_is_weather_mescal(""));
    assert(!rw_proc_is_weather_mescal("AppStore"));
    assert(!rw_proc_is_weather_mescal("appstored"));
    assert(!rw_proc_is_weather_mescal("SpringBoard"));
    assert(!rw_proc_is_weather_mescal("chronod"));
    assert(!rw_proc_is_weather_mescal("WeatherPoster"));
    assert(!rw_proc_is_weather_mescal("weatherd2"));

    assert(rw_weather_mescal_image_wants_rehook(true, "AppleMediaServices"));
    assert(rw_weather_mescal_image_wants_rehook(true, "WeatherKit"));
    assert(rw_weather_mescal_image_wants_rehook(true, "WeatherCore"));
    assert(rw_weather_mescal_image_wants_rehook(true, "WeatherFoundation"));
    assert(rw_weather_mescal_image_wants_rehook(true, "StoreServices"));
    assert(!rw_weather_mescal_image_wants_rehook(false, "AppleMediaServices"));
    assert(!rw_weather_mescal_image_wants_rehook(true, "UIKitCore"));
    assert(!rw_weather_mescal_image_wants_rehook(true, NULL));
    assert(!rw_weather_mescal_image_wants_rehook(true, ""));

    puts("PASS weather_mescal: 21 cases passed");
    return 0;
}}
"""
    c_path = work / "test_weather_mescal.c"
    bin_path = work / "test_weather_mescal"
    c_path.write_text(c_test, encoding="utf-8")
    is_mac = platform.system() == "Darwin"
    cc = ["xcrun", "clang"] if is_mac else ["gcc"]
    subprocess.run(cc + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                         "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                         "-g", "-O1", str(c_path), "-o", str(bin_path)], check=True)
    out = subprocess.check_output([str(bin_path)], text=True)
    print(out.strip())
    assert "PASS weather_mescal: 21 cases passed" in out
    (work / "result.json").write_text(json.dumps({"status": "passed", "c_assertions": 21}, indent=2) + "\n", encoding="utf-8")

if __name__ == "__main__":
    main()
