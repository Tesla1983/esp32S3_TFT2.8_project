#!/usr/bin/env python3
"""Render the GitHub Release body passed to softprops/action-gh-release@v2.

单一来源：tools/release_body.md.tmpl + FIRMWARE_FLAGS（与构建参数 / CMakeCache
门禁 / BUILD_INFO.txt 共用）。CI 在发布前渲染出 dist/RELEASE_BODY.md，并通过
body_path 直接交给 Release action，保证校验过的文件就是最终发布的正文。
"""
import argparse
import os
import pathlib
import re
import string
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
TEMPLATE = ROOT / "tools" / "release_body.md.tmpl"
FLAG_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=[A-Za-z0-9_.:/+-]+$")


def parse_flags(raw: str) -> list[str]:
    tokens = (raw or "").split()
    if not tokens:
        raise ValueError("FIRMWARE_FLAGS 为空")
    for tok in tokens:
        if not FLAG_RE.match(tok):
            raise ValueError(f"FIRMWARE_FLAGS 含不安全 token：{tok!r}")
    return tokens


def build_info_flags(path: pathlib.Path) -> str:
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("flags="):
            return line[len("flags="):].strip()
    raise ValueError(f"{path} 缺少 flags= 行")


def render(flags_raw: str, sha: str, repo: str, build_info: pathlib.Path | None) -> str:
    flags = " ".join(parse_flags(flags_raw))
    if not sha or not repo:
        raise ValueError("GITHUB_SHA / GITHUB_REPOSITORY 不能为空")
    if build_info is not None:
        info_flags = build_info_flags(build_info)
        if info_flags != flags:
            raise ValueError(f"BUILD_INFO flags 与 FIRMWARE_FLAGS 不一致：{info_flags!r} != {flags!r}")
    values = {"FIRMWARE_FLAGS": flags, "GITHUB_SHA": sha, "GITHUB_REPOSITORY": repo}
    body = string.Template(TEMPLATE.read_text(encoding="utf-8")).substitute(values)
    if "$" in body:
        raise ValueError("渲染后正文仍有未替换的 $ 占位符")
    expected = f"- 构建开关：`{flags}`"
    got = [l for l in body.splitlines() if l.startswith("- 构建开关：")]
    if got != [expected]:
        raise ValueError(f"正文构建开关行不符：{got!r} != {[expected]!r}")
    return body


def selftest() -> None:
    flags = "APP_EC11_TEST=1 APP_EC11_AUTOSHOW=0 APP_LORA_TEST=1 APP_LORA_SHADOW=1 APP_LORA_CORE=1 APP_MQTT_REPORT=0 APP_RUN_LVGL_BENCHMARK=0"
    sha = "a" * 40
    repo = "Tesla1983/esp32S3_TFT2.8_project"
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        bi = pathlib.Path(td) / "BUILD_INFO.txt"
        bi.write_text(f"commit={sha}\nflags={flags}\n", encoding="utf-8")
        body = render(flags, sha, repo, bi)
        assert sha in body and repo in body and flags in body
        bad_bi = bi.with_name("BAD.txt")
        bad_bi.write_text("flags=APP_EC11_TEST=0\n", encoding="utf-8")
        try:
            render(flags, sha, repo, bad_bi)
        except ValueError:
            pass
        else:
            raise AssertionError("BUILD_INFO 不一致未被拒绝")
        try:
            render("APP_EC11_TEST=1 *", sha, repo, None)
        except ValueError:
            pass
        else:
            raise AssertionError("不安全 token 未被拒绝")
    print("RELEASE_BODY_SELFTEST: PASS")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=pathlib.Path, help="渲染输出路径（如 dist/RELEASE_BODY.md）")
    ap.add_argument("--build-info", type=pathlib.Path, help="待比对的 BUILD_INFO.txt")
    ap.add_argument("--flags", default=os.environ.get("FIRMWARE_FLAGS", ""))
    ap.add_argument("--sha", default=os.environ.get("GITHUB_SHA", ""))
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        selftest()
        return 0
    body = render(args.flags, args.sha, args.repo, args.build_info)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(body, encoding="utf-8")
    print(f"RELEASE_BODY_RENDER_OK: {args.flags}" + (f" -> {args.out}" if args.out else ""))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(f"RELEASE_BODY_ERROR: {e}", file=sys.stderr)
        sys.exit(1)
