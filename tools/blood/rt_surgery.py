#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 Blood 的 wasm32 rt.ll 手术成 Xtensa/ESP-IDF 可链接版本。

用法：
    python tools/blood/rt_surgery.py <rt.ll> <rt_xtensa.o> [--clang PATH]

做的事（全部离线文本手术，不改 Blood 编译器）：
  1. 复用 ir2xtensa.rewrite（换 triple/datalayout/属性/TLS/对齐/malloc 改绑）
  2. 删除与 newlib/libgcc 冲突的 libc 函数定义，改为 declare（由 IDF newlib 提供）
  3. blood_alloc/blood_free 改为调用 C 垫片 m1_blood_alloc/m1_blood_free（ESP-IDF 堆）
  4. __blood_wasm_grow_to 改成 `ret i1 false`（不再用 llvm.wasm.memory.* 内建）
  5. trap 记录函数 __blood_wasm_record_trap[_id] 删除定义，改由 C 垫片实现（可恢复 trap 桥）
  6. 其余非 `__blood*`/`blood_*` 定义（libc/pthread/OS 桩）全部删除，避免与 IDF 多定义

严格门禁：grow_to/trap 函数必须按预期找到并被替换，否则报错（Blood 升级后运行时布局
变化必须显式处理，不能静默放行）。
"""
from __future__ import annotations

import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from ir2xtensa import BloodIRError, compile_ll, find_clang, rewrite  # noqa: E402

LIBC_DROP = {
    "malloc": "declare noalias ptr @malloc(i32) nounwind",
    "free": "declare void @free(ptr) nounwind",
    "calloc": "declare ptr @calloc(i32, i32) nounwind",
    "realloc": "declare ptr @realloc(ptr, i32) nounwind",
    "posix_memalign": "declare i32 @posix_memalign(ptr, i32, i32) nounwind",
    "memcpy": "declare ptr @memcpy(ptr, ptr, i32) nounwind",
    "memmove": "declare ptr @memmove(ptr, ptr, i32) nounwind",
    "memset": "declare ptr @memset(ptr, i32, i32) nounwind",
    "memchr": "declare ptr @memchr(ptr, i32, i32) nounwind",
    "strlen": "declare i32 @strlen(ptr) nounwind",
    "memcmp": "declare i32 @memcmp(ptr, ptr, i32) nounwind",
    "strcmp": "declare i32 @strcmp(ptr, ptr) nounwind",
    "strtod": "declare double @strtod(ptr, ptr) nounwind",
    "getenv": "declare ptr @getenv(ptr) nounwind",
    "_exit": "declare void @_exit(i32) noreturn nounwind",
    "__errno_location": "declare ptr @__errno_location() nounwind",
    "fma": "declare double @fma(double, double, double) nounwind",
    "fmaf": "declare float @fmaf(float, float, float) nounwind",
    "fmod": "declare double @fmod(double, double) nounwind",
    "fmodf": "declare float @fmodf(float, float) nounwind",
    "__extendhfsf2": "declare float @__extendhfsf2(i16) nounwind",
    "__extendhfdf2": "declare double @__extendhfdf2(i16) nounwind",
}

BLOOD_ALLOC = """define hidden ptr @blood_alloc(i32 %size, i32 %align) #0 {
entry:
  %p = call ptr @m1_blood_alloc(i32 %size, i32 %align)
  ret ptr %p
}
define hidden void @blood_free(ptr %p, i32 %size) #0 {
entry:
  call void @m1_blood_free(ptr %p, i32 %size)
  ret void
}
"""

GROW_STUB = """define internal i1 @__blood_wasm_grow_to(i64 %end64) #0 {
entry:
  ret i1 false
}
"""

KEEP_EXTRA = {
    "__multi3", "__ashlti3", "__ashrti3", "__lshrti3",
    "__divti3", "__udivti3", "__modti3", "__umodti3",
}


def _drop_func(text: str, name: str) -> tuple[str, bool]:
    pat = re.compile(r"^define [^\n]*@" + re.escape(name) + r"\(.*?^\}\n", re.M | re.S)
    m = pat.search(text)
    if not m:
        return text, False
    return text[:m.start()] + text[m.end():], True


def surgery(rt_ll: str, where: str = "rt.ll") -> str:
    """对 rt.ll 执行手术并自检；返回可编译的 Xtensa IR。"""
    ll = rewrite(rt_ll, where, is_rt=True)

    # wasm memory intrinsics 声明（grow_to 会整体替换，之后必须无残留）
    ll = re.sub(r"^declare [^\n]*@llvm\.wasm\.memory\.[^\n]*\n", "", ll, flags=re.M)

    # libc 冲突定义 -> declare
    for name, decl in LIBC_DROP.items():
        ll, dropped = _drop_func(ll, name)
        if dropped:
            ll += "\n" + decl + "\n"

    # malloc 族已被 rewrite 改绑到 8 字节对齐 C 垫片，这里补齐垫片声明
    ll += ("\ndeclare noalias ptr @m1_blood_malloc8(i32)\n"
           "declare ptr @m1_blood_calloc8(i32, i32)\n"
           "declare ptr @m1_blood_realloc8(ptr, i32)\n"
           "declare void @m1_blood_free8(ptr)\n")

    # blood_alloc/blood_free 替换为垫片调用
    for name in ("blood_alloc", "blood_free"):
        ll, dropped = _drop_func(ll, name)
        if not dropped:
            raise BloodIRError(f"{where}: 期望存在 @{name} 定义，未找到（Blood 运行时布局变化？）")
    ll += "\n" + BLOOD_ALLOC
    ll += "\ndeclare ptr @m1_blood_alloc(i32, i32)\n"
    ll += "declare void @m1_blood_free(ptr, i32)\n"

    # trap 记录函数 -> 外部 C 垫片（可恢复 trap 桥）
    for name in ("__blood_wasm_record_trap_id", "__blood_wasm_record_trap"):
        ll, dropped = _drop_func(ll, name)
        if not dropped:
            raise BloodIRError(f"{where}: 期望存在 @{name} 定义，未找到（Blood 运行时布局变化？）")
    ll += ("\ndeclare void @__blood_wasm_record_trap_id(i32, i32, i32)\n"
           "declare void @__blood_wasm_record_trap(i32, ptr)\n")

    # grow_to 桩化（不再用 wasm memory.grow）
    # 注意：rewrite 已把 define private -> internal，正则必须匹配 internal。
    pat = re.compile(r"^define internal i1 @__blood_wasm_grow_to\(.*?^\}\n", re.M | re.S)
    ll, n = pat.subn(GROW_STUB, ll, count=1)
    if n != 1:
        raise BloodIRError(f"{where}: 未能替换 @__blood_wasm_grow_to（找到 {n} 处）")
    if "@llvm.wasm." in ll:
        raise BloodIRError(f"{where}: grow_to 桩化后仍残留 @llvm.wasm.* 引用")

    # 其余非 Blood 运行时符号（libc/pthread/OS 桩）全部删除定义，避免与 IDF 多定义；
    # 只保留 __blood*/blood_* 与 128 位整数辅助。
    out_parts: list[str] = []
    dropped_defs: list[str] = []
    for part in re.split(r"(?m)^(?=define )", ll):
        m = re.match(r"define [^\n]*@([A-Za-z0-9_.$]+)\(", part)
        if m:
            nm = m.group(1)
            if not (nm.startswith("__blood") or nm.startswith("blood_") or nm in KEEP_EXTRA):
                dropped_defs.append(nm)
                continue
        out_parts.append(part)
    ll = "".join(out_parts)

    if "thread_local" in ll or "llvm.threadlocal.address" in ll:
        raise BloodIRError(f"{where}: 手术完成后仍残留 TLS 形态")
    return ll


def main(argv: list[str]) -> int:
    args = [a for a in argv[1:] if not a.startswith("--")]
    clang_arg = None
    if "--clang" in argv:
        i = argv.index("--clang")
        clang_arg = argv[i + 1]
        args = [a for a in args if a != clang_arg]
    if len(args) < 2:
        print("usage: rt_surgery.py <rt.ll> <rt_xtensa.o> [--clang PATH]", file=sys.stderr)
        return 2
    src, out = pathlib.Path(args[0]), pathlib.Path(args[1])
    try:
        clang = find_clang(clang_arg)
        ll = surgery(src.read_text(encoding="utf-8"), src.name)
        compile_ll(ll, out, clang)
    except BloodIRError as e:
        print(f"[blood-rt] ERROR: {e}", file=sys.stderr)
        return 1
    print(f"OK rt surgery {src.name} -> {out} ({out.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
