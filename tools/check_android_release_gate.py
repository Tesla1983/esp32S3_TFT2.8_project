#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Android app 正式发布门禁（方案 §2「构建与分发」发布门禁第 1-7 点，M4）。

设计：
- 纯逻辑核心 + 注入式 API fetcher（输入结构化数据，不直接依赖网络），离线可测；
- `--selftest` 用内置夹具离线跑全部正例与负例（§2 第 7 点），退出码 0=全过、1=有失败；
- 门禁任何 API 失败/限流/缺资产（meta/APK/SHA256SUMS）/缺清单条目/格式错/SHA 不符
  ⇒ fail-closed（不降级、不跳过）；
- 只用 Python 标准库；token 仅经环境变量 GITHUB_TOKEN 注入，本文件不含任何凭据。

CLI（CI 用，门禁在创建 Release 之前执行）：
    python3 tools/check_android_release_gate.py \
        --repo OWNER/REPO --tag app-v0.2.0 --build-sha <40hex> \
        --version-code 3 --version-name 0.2.0 --cert-sha256 <64hex> \
        [--package-name com.tesla.envtelemetry] \
        [--manifest android/release-manifest.json] [--api-base https://api.github.com]

退出码：0=全部通过；1=存在失败（fail-closed）。
"""

import argparse
import hashlib
import json
import os
import re
import sys
import urllib.error
import urllib.request

API_BASE = "https://api.github.com"
TAG_PREFIX = "app-v"
PACKAGE_NAME = "com.tesla.envtelemetry"
PER_PAGE = 100
META_ASSET_NAME = "release-meta.json"
APK_ASSET_NAME = "app-release.apk"
SUMS_ASSET_NAME = "SHA256SUMS.txt"
META_FIELDS = ("versionCode", "versionName", "tag", "commit", "certSha256", "packageName")
MANIFEST_FIELDS = ("tag", "versionCode", "versionName", "commit",
                   "certSha256", "packageName", "metaSha256",
                   "apkSha256", "checksumsSha256")
SHA1_RE = re.compile(r"^[0-9a-f]{40}$")
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
TAG_RE = re.compile(r"^app-v.+$")
VERSION_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")


class ApiError(Exception):
    """GitHub API / 网络层失败：一律 fail-closed，不做任何降级查询。"""


class MetaError(Exception):
    """release-meta.json / 清单条目结构错误：fail-closed。"""


# ---------------------------------------------------------------------------
# 注入式 fetcher
# ---------------------------------------------------------------------------

def make_github_fetcher(token, api_base=None):
    """返回 fetch(url, headers=None) -> (status:int, headers:dict, body:bytes)。

    统一认证口径：全部请求复用同一个 GITHUB_TOKEN，禁止回退匿名查询；
    仅网络层错误（连接失败等）抛 ApiError，HTTP 状态码交由调用方判定
    （403/429/5xx 由调用方按 fail-closed 处理）。
    """
    base = api_base or API_BASE

    def fetch(url, headers=None):
        req = urllib.request.Request(url)
        req.add_header("Authorization", "Bearer " + token)
        req.add_header("Accept", "application/vnd.github+json")
        req.add_header("X-GitHub-Api-Version", "2022-11-28")
        req.add_header("User-Agent", "check_android_release_gate")
        if headers:
            for k, v in headers.items():
                req.add_header(k, v)
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                return resp.status, dict(resp.headers), resp.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers or {}), e.read() or b""
        except (urllib.error.URLError, OSError, ValueError) as e:
            raise ApiError("网络错误 %s: %s" % (url, e)) from None

    return fetch


def link_next(headers):
    """解析 Link 头中的 rel="next"；无则返回 None（已到末页）。"""
    link = headers.get("Link") or headers.get("link") or ""
    for part in link.split(","):
        segs = part.split(";")
        if len(segs) < 2:
            continue
        url = segs[0].strip()
        if url.startswith("<") and url.endswith(">"):
            url = url[1:-1]
        for p in segs[1:]:
            if p.strip() == 'rel="next"':
                return url
    return None


def fetch_json_pages(fetch, first_url, what):
    """per_page=100 逐页遍历，直到 Link 无 rel="next" 才算到达末页。

    403/429/5xx/非 200/响应非 JSON 列表/网络错误/下一页失败 ⇒ ApiError（fail-closed）。
    """
    items = []
    url = first_url
    while url is not None:
        status, headers, body = fetch(url)
        if status in (403, 429) or status >= 500:
            raise ApiError("%s 被拒/限流 HTTP %d（fail-closed）: %s" % (what, status, url))
        if status != 200:
            raise ApiError("%s 请求失败 HTTP %d（fail-closed）: %s" % (what, status, url))
        try:
            page = json.loads(body.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as e:
            raise ApiError("%s 响应不是合法 JSON（fail-closed）: %s" % (what, e)) from None
        if not isinstance(page, list):
            raise ApiError("%s 响应不是 JSON 列表（fail-closed）: %s" % (what, url))
        items.extend(page)
        url = link_next(headers)  # 无 rel="next" ⇒ 到达末页
    return items


# ---------------------------------------------------------------------------
# 元数据解析与校验（纯函数）
# ---------------------------------------------------------------------------

def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def norm_cert(value):
    return value.strip().lower().replace(":", "")


def parse_meta(data):
    """严格解析 release-meta.json 资产字节：合法 JSON + 字段完整 + 类型正确。"""
    try:
        meta = json.loads(data.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as e:
        raise MetaError("release-meta.json 不是合法 JSON: %s" % e) from None
    if not isinstance(meta, dict):
        raise MetaError("release-meta.json 顶层不是 JSON 对象")
    for k in META_FIELDS:
        if k not in meta:
            raise MetaError("release-meta.json 缺少字段 %s" % k)
    code = meta["versionCode"]
    if isinstance(code, bool) or not isinstance(code, int) or code <= 0:
        raise MetaError("release-meta.json versionCode 必须为正整数")
    if not isinstance(meta["versionName"], str) or not meta["versionName"]:
        raise MetaError("release-meta.json versionName 非法")
    if not isinstance(meta["tag"], str) or not meta["tag"].startswith(TAG_PREFIX):
        raise MetaError("release-meta.json tag 非法")
    if not isinstance(meta["commit"], str) or not SHA1_RE.match(meta["commit"]):
        raise MetaError("release-meta.json commit 非法")
    if not isinstance(meta["certSha256"], str) or not HEX64_RE.match(norm_cert(meta["certSha256"])):
        raise MetaError("release-meta.json 证书指纹格式错误")
    if not isinstance(meta["packageName"], str) or meta["packageName"] != PACKAGE_NAME:
        raise MetaError("release-meta.json packageName 不符（期望 %s）" % PACKAGE_NAME)
    return {
        "versionCode": code,
        "versionName": meta["versionName"],
        "tag": meta["tag"],
        "commit": meta["commit"],
        "certSha256": norm_cert(meta["certSha256"]),
        "packageName": meta["packageName"],
    }


def validate_manifest_entry(entry):
    """校验 android/release-manifest.json 单条记录，返回规范化条目。"""
    if not isinstance(entry, dict):
        raise MetaError("清单条目不是 JSON 对象")
    for k in MANIFEST_FIELDS:
        if k not in entry:
            raise MetaError("清单条目缺少字段 %s" % k)
    tag = entry["tag"]
    code = entry["versionCode"]
    if not isinstance(tag, str) or not tag.startswith(TAG_PREFIX):
        raise MetaError("清单条目 tag 非法")
    if isinstance(code, bool) or not isinstance(code, int) or code <= 0:
        raise MetaError("清单条目 versionCode 必须为正整数")
    if not isinstance(entry["versionName"], str) or not entry["versionName"]:
        raise MetaError("清单条目 versionName 非法")
    if not isinstance(entry["commit"], str) or not SHA1_RE.match(entry["commit"]):
        raise MetaError("清单条目 commit 非法")
    if not isinstance(entry["certSha256"], str) or not HEX64_RE.match(norm_cert(entry["certSha256"])):
        raise MetaError("清单条目证书指纹格式错误")
    if not isinstance(entry["packageName"], str) or not entry["packageName"]:
        raise MetaError("清单条目 packageName 非法")
    if not isinstance(entry["metaSha256"], str) or not HEX64_RE.match(entry["metaSha256"].lower()):
        raise MetaError("清单条目 metaSha256 格式错误")
    for field in ("apkSha256", "checksumsSha256"):
        if not isinstance(entry[field], str) or not HEX64_RE.match(entry[field].lower()):
            raise MetaError("清单条目 %s 格式错误" % field)
    return {
        "tag": tag,
        "versionCode": code,
        "versionName": entry["versionName"],
        "commit": entry["commit"],
        "certSha256": norm_cert(entry["certSha256"]),
        "packageName": entry["packageName"],
        "metaSha256": entry["metaSha256"].lower(),
        "apkSha256": entry["apkSha256"].lower(),
        "checksumsSha256": entry["checksumsSha256"].lower(),
    }


def formal_releases(raw_releases):
    """过滤 draft=false && prerelease=false && tag_name 以 app-v 开头；结构异常 fail-closed。"""
    out = []
    for r in raw_releases:
        if not isinstance(r, dict):
            raise MetaError("Release 列表元素不是 JSON 对象")
        draft = r.get("draft")
        prerelease = r.get("prerelease")
        tag_name = r.get("tag_name")
        if not isinstance(draft, bool) or not isinstance(prerelease, bool):
            raise MetaError("Release %r 缺少 draft/prerelease 布尔字段" % (tag_name,))
        if not isinstance(tag_name, str):
            raise MetaError("Release tag_name 非法")
        if draft or prerelease or not tag_name.startswith(TAG_PREFIX):
            continue
        out.append(r)
    return out


def compare_meta_entry(tag_name, meta, meta_sha, apk_sha, sums_sha, entry, failures):
    """Release 资产与仓库清单条目交叉校验（meta/APK/SHA256SUMS 的 SHA256 + 全字段一致）。"""
    if entry["metaSha256"] != meta_sha:
        failures.append("%s: 资产 SHA256 与清单 metaSha256 不符（资产可能被替换，fail-closed）" % tag_name)
    if entry["apkSha256"] != apk_sha:
        failures.append("%s: APK 资产 SHA256 与清单 apkSha256 不符（APK 可能被单独替换，fail-closed）" % tag_name)
    if entry["checksumsSha256"] != sums_sha:
        failures.append("%s: SHA256SUMS.txt 资产 SHA256 与清单 checksumsSha256 不符（校验和文件可能被替换，fail-closed）" % tag_name)
    mismatches = []
    if meta["versionCode"] != entry["versionCode"]:
        mismatches.append("versionCode(%s!=%s)" % (meta["versionCode"], entry["versionCode"]))
    if meta["versionName"] != entry["versionName"]:
        mismatches.append("versionName(%s!=%s)" % (meta["versionName"], entry["versionName"]))
    if meta["commit"] != entry["commit"]:
        mismatches.append("commit")
    if meta["certSha256"] != entry["certSha256"]:
        mismatches.append("证书指纹")
    if meta["packageName"] != entry["packageName"]:
        mismatches.append("packageName")
    if mismatches:
        failures.append("%s: meta 资产与清单条目字段不一致: %s" % (tag_name, ", ".join(mismatches)))


# ---------------------------------------------------------------------------
# API 查询（经注入 fetch，便于离线自测）
# ---------------------------------------------------------------------------

def resolve_tag_commit(fetch, repo, tag):
    """解析 tag 指向的 commit SHA（annotated tag 自动解引用）。"""
    status, _h, body = fetch("%s/repos/%s/git/ref/tags/%s" % (API_BASE, repo, tag))
    if status != 200:
        raise ApiError("查询 tag ref 失败 HTTP %d（fail-closed）" % status)
    try:
        ref = json.loads(body.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as e:
        raise ApiError("tag ref 响应不是合法 JSON: %s" % e) from None
    obj = ref.get("object") if isinstance(ref, dict) else None
    if not isinstance(obj, dict):
        raise ApiError("tag ref 响应结构错误")
    sha, typ = obj.get("sha"), obj.get("type")
    if typ == "tag":
        status, _h, body = fetch("%s/repos/%s/git/tags/%s" % (API_BASE, repo, sha))
        if status != 200:
            raise ApiError("解引用 annotated tag 失败 HTTP %d（fail-closed）" % status)
        try:
            tag_obj = json.loads(body.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as e:
            raise ApiError("tag 对象响应不是合法 JSON: %s" % e) from None
        obj = tag_obj.get("object") if isinstance(tag_obj, dict) else None
        if not isinstance(obj, dict):
            raise ApiError("tag 对象响应结构错误")
        sha, typ = obj.get("sha"), obj.get("type")
    if not isinstance(sha, str) or not SHA1_RE.match(sha):
        raise ApiError("tag 指向对象不是合法 commit SHA")
    return sha


def download_release_assets(fetch, repo, release):
    """下载某 Release 的三个正式资产（release-meta.json / app-release.apk / SHA256SUMS.txt），
    返回 (meta, meta_sha, apk_sha, sums_sha)。缺资产/URL 非法/下载失败 ⇒ fail-closed。"""
    rel_id = release.get("id")
    if isinstance(rel_id, bool) or not isinstance(rel_id, int):
        raise MetaError("Release id 非法")
    assets = fetch_json_pages(
        fetch,
        "%s/repos/%s/releases/%d/assets?per_page=%d" % (API_BASE, repo, rel_id, PER_PAGE),
        "Release 资产列表",
    )
    bodies = {}
    for name in (META_ASSET_NAME, APK_ASSET_NAME, SUMS_ASSET_NAME):
        asset = None
        for a in assets:
            if isinstance(a, dict) and a.get("name") == name:
                asset = a
                break
        if asset is None:
            raise MetaError("缺少 %s 资产" % name)
        asset_url = asset.get("url")
        if not isinstance(asset_url, str) or not asset_url.startswith(API_BASE + "/"):
            raise MetaError("%s 资产 URL 非法" % name)
        status, _h, body = fetch(asset_url, headers={"Accept": "application/octet-stream"})
        if status != 200:
            raise ApiError("下载 %s 资产失败 HTTP %d（fail-closed）" % (name, status))
        bodies[name] = body
    meta = parse_meta(bodies[META_ASSET_NAME])
    return (meta,
            sha256_hex(bodies[META_ASSET_NAME]),
            sha256_hex(bodies[APK_ASSET_NAME]),
            sha256_hex(bodies[SUMS_ASSET_NAME]))


# ---------------------------------------------------------------------------
# 门禁核心
# ---------------------------------------------------------------------------

def run_gate(repo, tag, build_commit, version_code, version_name,
             cert_sha256, package_name, manifest, fetch):
    """执行全部门禁检查，返回失败列表（空 = 通过）。任何 API 失败均 fail-closed。"""
    failures = []
    tag_valid = isinstance(tag, str) and bool(TAG_RE.match(tag))

    # 0. 本地输入合法性
    if not tag_valid:
        failures.append("tag 必须匹配 ^app-v：非法 tag %r" % (tag,))
    if isinstance(version_code, bool) or not isinstance(version_code, int) or version_code <= 0:
        failures.append("versionCode 必须为正整数：got %r" % (version_code,))
    if not isinstance(version_name, str) or not VERSION_NAME_RE.match(version_name):
        failures.append("versionName 非法: %r" % (version_name,))
    cert_norm = None
    if cert_sha256 is not None:
        cert_norm = norm_cert(cert_sha256)
        if not HEX64_RE.match(cert_norm):
            failures.append("证书指纹格式错误（期望 64 位十六进制）: %r" % (cert_sha256,))
            cert_norm = None
    if package_name != PACKAGE_NAME:
        failures.append("包名不符（期望 %s，实际 %s）" % (PACKAGE_NAME, package_name))
    if tag_valid and isinstance(version_name, str) and tag != TAG_PREFIX + version_name:
        failures.append("tag 与 versionName 不一致（tag=%s versionName=%s）" % (tag, version_name))

    # 1. tag 提交 == 构建提交
    if tag_valid:
        try:
            tag_commit = resolve_tag_commit(fetch, repo, tag)
            if tag_commit != build_commit:
                failures.append("tag 提交(%s) != 构建提交(%s)" % (tag_commit, build_commit))
        except ApiError as e:
            failures.append("查询 tag 提交失败（fail-closed）: %s" % e)

    # 2. 同名 Release 已存在 ⇒ 失败（防 rerun / 重复发布）
    if tag_valid:
        try:
            status, _h, _b = fetch("%s/repos/%s/releases/tags/%s" % (API_BASE, repo, tag))
            if status == 200:
                failures.append("同名 Release 已存在（tag=%s），疑似重复发布（fail-closed）" % tag)
            elif status != 404:
                failures.append("查询同名 Release 失败 HTTP %d（fail-closed）" % status)
        except ApiError as e:
            failures.append("查询同名 Release 网络错误（fail-closed）: %s" % e)

    # 3. 全分页列出 Release（draft=false && prerelease=false && app-v*），
    #    逐个下载三个正式资产（meta/APK/SHA256SUMS），校验 meta 与 Release 本身
    #    一致（meta.tag==tag_name、meta.versionName==tag 去前缀），并与仓库清单
    #    条目交叉校验三个 SHA256 + 全字段
    api_ok = True
    formal = []
    try:
        raw = fetch_json_pages(
            fetch,
            "%s/repos/%s/releases?per_page=%d" % (API_BASE, repo, PER_PAGE),
            "Release 列表",
        )
        formal = formal_releases(raw)
    except (ApiError, MetaError) as e:
        api_ok = False
        failures.append("列出/过滤 Release 失败（fail-closed）: %s" % e)

    manifest_by_tag = {}
    if api_ok:
        if not isinstance(manifest, dict) or not isinstance(manifest.get("releases"), list):
            api_ok = False
            failures.append("仓库清单 android/release-manifest.json 格式错误（fail-closed）")
        else:
            for entry in manifest["releases"]:
                try:
                    norm = validate_manifest_entry(entry)
                except MetaError as e:
                    failures.append("仓库清单条目格式错误: %s" % e)
                    continue
                if norm["tag"] in manifest_by_tag:
                    failures.append("仓库清单条目 tag 重复: %s" % norm["tag"])
                manifest_by_tag[norm["tag"]] = norm

    validated_metas = []
    api_tags = set()
    if api_ok:
        for r in formal:
            tag_name = r.get("tag_name")
            api_tags.add(tag_name)
            try:
                meta, meta_sha, apk_sha, sums_sha = download_release_assets(fetch, repo, r)
            except (ApiError, MetaError) as e:
                failures.append("Release %s 资产校验失败（fail-closed）: %s" % (tag_name, e))
                continue
            # meta 与 Release 本身一致性（meta 整体被替换而不改 tag 字段也拦得住）
            if meta["tag"] != tag_name:
                failures.append("%s: meta.tag(%s) 与 Release tag_name(%s) 不一致（fail-closed）"
                                % (tag_name, meta["tag"], tag_name))
            expected_name = tag_name[len(TAG_PREFIX):]
            if meta["versionName"] != expected_name:
                failures.append("%s: meta.versionName(%s) 与 tag 不一致（期望 %s，fail-closed）"
                                % (tag_name, meta["versionName"], expected_name))
            entry = manifest_by_tag.get(tag_name)
            if entry is None:
                failures.append("仓库清单缺少条目: %s（需人工补录，fail-closed）" % tag_name)
            else:
                compare_meta_entry(tag_name, meta, meta_sha, apk_sha, sums_sha, entry, failures)
            validated_metas.append(meta)

        manifest_tags = set(manifest_by_tag)
        if manifest_tags != api_tags:
            only_manifest = sorted(manifest_tags - api_tags) or "{}"
            only_api = sorted(api_tags - manifest_tags) or "{}"
            failures.append(
                "仓库清单 tag 集合 != API 正式 Release tag 集合（fail-closed）："
                "仅清单有=%s 仅API有=%s" % (only_manifest, only_api)
            )

    # 4. versionCode 单调递增 / versionName 未出现（基于校验通过的元数据）
    if api_ok and validated_metas:
        max_code = max(m["versionCode"] for m in validated_metas)
        if isinstance(version_code, int) and not isinstance(version_code, bool) and version_code <= max_code:
            failures.append("versionCode(%s) 未大于历史最大 versionCode(%d)" % (version_code, max_code))
        hist_names = set(m["versionName"] for m in validated_metas)
        for entry in manifest_by_tag.values():
            hist_names.add(entry["versionName"])
        if isinstance(version_name, str) and version_name in hist_names:
            failures.append("versionName 已出现过: %s" % version_name)

    return failures


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def load_manifest(path):
    with open(path, "rb") as f:
        raw = f.read()
    data = json.loads(raw.decode("utf-8"))
    if not isinstance(data, dict) or not isinstance(data.get("releases"), list):
        raise ValueError('清单顶层必须是 {"releases": [...]}')
    return data


def main(argv):
    global API_BASE
    if "--selftest" in argv:
        return run_selftest()
    parser = argparse.ArgumentParser(description="Android app 正式发布门禁（M4）")
    parser.add_argument("--repo", required=True, help="owner/repo")
    parser.add_argument("--tag", required=True, help="发布 tag（app-v*）")
    parser.add_argument("--build-sha", required=True, help="构建提交 SHA（github.sha）")
    parser.add_argument("--version-code", required=True, type=int)
    parser.add_argument("--version-name", required=True)
    parser.add_argument("--cert-sha256", required=True, help="APK 证书 SHA-256（64 位十六进制）")
    parser.add_argument("--package-name", default=PACKAGE_NAME)
    parser.add_argument("--manifest", default="android/release-manifest.json")
    parser.add_argument("--api-base", default=API_BASE)
    args = parser.parse_args(argv)

    token = os.environ.get("GITHUB_TOKEN")
    if not token:
        print("GATE FAIL: GITHUB_TOKEN 缺失（禁止回退匿名查询，fail-closed）")
        return 1
    if not SHA1_RE.match(args.build_sha):
        print("GATE FAIL: build-sha 不是合法 40 位十六进制")
        return 1
    try:
        manifest = load_manifest(args.manifest)
    except (OSError, ValueError) as e:
        print("GATE FAIL: 读取仓库清单失败（fail-closed）: %s" % e)
        return 1
    API_BASE = args.api_base
    fetch = make_github_fetcher(token, args.api_base)
    failures = run_gate(
        repo=args.repo,
        tag=args.tag,
        build_commit=args.build_sha,
        version_code=args.version_code,
        version_name=args.version_name,
        cert_sha256=args.cert_sha256,
        package_name=args.package_name,
        manifest=manifest,
        fetch=fetch,
    )
    if failures:
        print("GATE FAIL (%d):" % len(failures))
        for f in failures:
            print("  - %s" % f)
        return 1
    print("GATE PASS: %s 满足全部发布门禁（§2 第 1-7 点）" % args.tag)
    return 0


# ---------------------------------------------------------------------------
# 离线自测（--selftest）：正例 + 全部负例（§2 第 7 点）
# ---------------------------------------------------------------------------

COMMIT_A = "a" * 40
COMMIT_B = "b" * 40
COMMIT_C = "c" * 40
CERT_OK = "bc2e96e99d57e7772dc90d38f4c37577a011acb4887b3aab4ccb1ee9897f2d09"
CERT_BAD = "zzzz-not-a-fingerprint"
REPO = "example/envtelemetry"

# 历史 Release 的 APK / SHA256SUMS.txt 夹具字节及其 SHA256（清单默认值）
HIST_APK = b"PK\x03\x04 historical signed apk bytes"
HIST_SUMS = (sha256_hex(HIST_APK) + "  app-release.apk\n"
             + "0" * 64 + "  release-meta.json\n").encode("utf-8")
APK_OK_SHA = sha256_hex(HIST_APK)
SUMS_OK_SHA = sha256_hex(HIST_SUMS)


def api_url(path):
    return API_BASE + "/repos/" + REPO + path


def releases_page_url(page):
    if page == 1:
        return api_url("/releases?per_page=%d" % PER_PAGE)
    return api_url("/releases?per_page=%d&page=%d" % (PER_PAGE, page))


def meta_bytes(tag, version_code, version_name, commit=COMMIT_A,
               cert=CERT_OK, package=PACKAGE_NAME):
    return json.dumps({
        "versionCode": version_code,
        "versionName": version_name,
        "tag": tag,
        "commit": commit,
        "certSha256": cert,
        "packageName": package,
    }, sort_keys=True).encode("utf-8")


def release_json(rel_id, tag, draft=False, prerelease=False):
    return {"id": rel_id, "tag_name": tag, "draft": draft, "prerelease": prerelease,
            "name": tag, "body": "body-text-is-NOT-trusted"}


def manifest_entry(tag, version_code, version_name, commit=COMMIT_A,
                   cert=CERT_OK, package=PACKAGE_NAME, meta_sha=None,
                   apk_sha=APK_OK_SHA, sums_sha=SUMS_OK_SHA):
    return {"tag": tag, "versionCode": version_code, "versionName": version_name,
            "commit": commit, "certSha256": cert, "packageName": package,
            "metaSha256": meta_sha, "apkSha256": apk_sha, "checksumsSha256": sums_sha}


def assets_triple(base_id):
    """一组完整正式资产（meta + APK + SHA256SUMS.txt），asset id 连续。"""
    return [
        {"id": base_id, "name": META_ASSET_NAME,
         "url": api_url("/releases/assets/%d" % base_id)},
        {"id": base_id + 1, "name": APK_ASSET_NAME,
         "url": api_url("/releases/assets/%d" % (base_id + 1))},
        {"id": base_id + 2, "name": SUMS_ASSET_NAME,
         "url": api_url("/releases/assets/%d" % (base_id + 2))},
    ]


def json_response(payload):
    return 200, {}, json.dumps(payload).encode("utf-8")


def page_response(payload, next_url=None):
    headers = {}
    if next_url:
        headers["Link"] = '<%s>; rel="next"' % next_url
    return 200, headers, json.dumps(payload).encode("utf-8")


class Fixture:
    """可编程假 API：按谓词路由；responder 可返回状态码或抛 ApiError 模拟限流/网络错误。"""

    def __init__(self):
        self.routes = []

    def route(self, matcher, responder):
        self.routes.append((matcher, responder))
        return self

    def fetch(self, url, headers=None):
        for matcher, responder in self.routes:
            if matcher(url):
                return responder(url)
        raise ApiError("fixture 未匹配的 URL: %s" % url)


def build_fixture(tag_ref_commit=COMMIT_B, same_name_status=404,
                  release_pages=None, assets_map=None, asset_data=None):
    """标准夹具：tag ref + 同名 Release 查询 + 分页 Release 列表 + 资产列表 + 资产下载。

    assets_map: {rel_id: [资产 dict]}；asset_data: {asset_id: 字节}（按资产 URL 路由）。
    """
    api = Fixture()
    api.route(lambda u: "/git/ref/tags/" in u, lambda u: json_response(
        {"ref": "refs/tags/app-vX",
         "object": {"sha": tag_ref_commit, "type": "commit"}}))
    api.route(lambda u: "/releases/tags/" in u, lambda u: (
        (same_name_status, {}, b"{}") if same_name_status != 404 else (404, {}, b"null")))
    pages = release_pages or []
    if not pages:
        api.route(lambda u: u == releases_page_url(1), lambda u: page_response([], None))
    for i, payload in enumerate(pages, start=1):
        nxt = releases_page_url(i + 1) if i < len(pages) else None
        api.route(lambda u, page=i: u == releases_page_url(page),
                  lambda u, p=payload, n=nxt: page_response(p, n))
    for rel_id, assets in (assets_map or {}).items():
        api.route(lambda u, rid=rel_id: ("/releases/%d/assets?" % rid) in u,
                  lambda u, a=assets: json_response(a))
    for asset_id, data in (asset_data or {}).items():
        asset_url = api_url("/releases/assets/%d" % asset_id)
        api.route(lambda u, target=asset_url: u == target,
                  lambda u, d=data: (200, {}, d))
    return api


def static_fetch_fixture(fetch_fn):
    f = Fixture()
    f.routes = [(lambda u: True, lambda u: fetch_fn(u))]
    return f


def run_fixture(name, fixture, manifest, tag, version_code, version_name,
                build_commit=COMMIT_B, cert=CERT_OK, package=PACKAGE_NAME,
                expect_fail=True, expect_keyword=None):
    failures = run_gate(
        repo=REPO, tag=tag, build_commit=build_commit,
        version_code=version_code, version_name=version_name,
        cert_sha256=cert, package_name=package, manifest=manifest, fetch=fixture.fetch,
    )
    problems = []
    if expect_fail and not failures:
        problems.append("期望失败但通过")
    if not expect_fail and failures:
        problems.append("期望通过但有失败: %s" % failures)
    if expect_keyword and failures and not any(expect_keyword in f for f in failures):
        problems.append("失败原因不含预期关键字 %r: %s" % (expect_keyword, failures))
    if problems:
        print("  [FAIL] %-36s %s" % (name, "; ".join(problems)))
        return False
    print("  [ok]   %-36s (%s)" % (name, failures[0] if failures else "pass"))
    return True


def run_selftest():
    print("check_android_release_gate.py --selftest")
    results = []

    # ---- 历史夹具：1 个正式 Release app-v0.1.0（id=11），三资产/清单一致 ----
    hist_meta = meta_bytes("app-v0.1.0", 2, "0.1.0", commit=COMMIT_A)
    hist_sha = sha256_hex(hist_meta)

    def hist_fixture(same_name_status=404, apk_data=HIST_APK, sums_data=HIST_SUMS):
        return build_fixture(
            tag_ref_commit=COMMIT_B, same_name_status=same_name_status,
            release_pages=[[release_json(11, "app-v0.1.0")]],
            assets_map={11: assets_triple(1)},
            asset_data={1: hist_meta, 2: apk_data, 3: sums_data})

    hist_manifest = {"releases": [manifest_entry(
        "app-v0.1.0", 2, "0.1.0", commit=COMMIT_A, meta_sha=hist_sha)]}
    empty_manifest = {"releases": []}

    # ---- 正例 ----
    results.append(run_fixture(
        "正例: 首个发布（无历史）",
        build_fixture(), empty_manifest, "app-v0.1.0", 1, "0.1.0",
        expect_fail=False))
    results.append(run_fixture(
        "正例: 有历史且一致",
        hist_fixture(), hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_fail=False))

    # ---- 负例 ----
    # 空列表：API 无正式 Release 但清单有条目 ⇒ 集合不等
    results.append(run_fixture(
        "负例: 空列表但清单有条目",
        build_fixture(), hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="集合"))

    # 同名 Release 已存在
    results.append(run_fixture(
        "负例: 同名 Release 已存在",
        hist_fixture(same_name_status=200), hist_manifest,
        "app-v0.2.0", 3, "0.2.0",
        expect_keyword="同名 Release 已存在"))

    # 截断分页：第 1 页带 rel="next"，第 2 页 403（未到末页即失败）
    def truncated_fetch(url, headers=None):
        if "/git/ref/tags/" in url:
            return json_response({"object": {"sha": COMMIT_B, "type": "commit"}})
        if "/releases/tags/" in url:
            return (404, {}, b"null")
        if url == releases_page_url(1):
            return page_response([release_json(11, "app-v0.1.0")],
                                 next_url=releases_page_url(2))
        if url == releases_page_url(2):
            return (403, {}, b"rate limited")
        raise ApiError("fixture 未匹配: " + url)

    results.append(run_fixture(
        "负例: 截断分页（第2页403）",
        static_fetch_fixture(truncated_fetch), hist_manifest,
        "app-v0.2.0", 3, "0.2.0",
        expect_keyword="fail-closed"))

    # 403 / 429 / 网络错误
    def status_fetch(status):
        def fetch(url, headers=None):
            if "/releases?per_page" in url:
                return (status, {}, b"denied")
            if "/git/ref/tags/" in url:
                return json_response({"object": {"sha": COMMIT_B, "type": "commit"}})
            if "/releases/tags/" in url:
                return (404, {}, b"null")
            raise ApiError("fixture 未匹配: " + url)
        return fetch

    results.append(run_fixture(
        "负例: Release 列表 403",
        static_fetch_fixture(status_fetch(403)), hist_manifest,
        "app-v0.2.0", 3, "0.2.0", expect_keyword="fail-closed"))
    results.append(run_fixture(
        "负例: Release 列表 429",
        static_fetch_fixture(status_fetch(429)), hist_manifest,
        "app-v0.2.0", 3, "0.2.0", expect_keyword="fail-closed"))

    def network_error_fetch(url, headers=None):
        raise ApiError("网络错误: connection reset")

    results.append(run_fixture(
        "负例: 网络错误",
        static_fetch_fixture(network_error_fetch), hist_manifest,
        "app-v0.2.0", 3, "0.2.0", expect_keyword="fail-closed"))

    # versionCode 相同 / 下降
    results.append(run_fixture(
        "负例: versionCode 相同",
        hist_fixture(), hist_manifest, "app-v0.2.0", 2, "0.2.0",
        expect_keyword="versionCode"))
    results.append(run_fixture(
        "负例: versionCode 下降",
        hist_fixture(), hist_manifest, "app-v0.2.0", 1, "0.2.0",
        expect_keyword="versionCode"))

    # versionName 未变：历史条目 versionName=0.2.0（旧 tag 命名不一致的遗留条目），
    # 新发布 tag app-v0.2.0 / versionName 0.2.0 与历史一致 ⇒ versionName 已出现过
    name_dup_meta = meta_bytes("app-v0.1.0", 2, "0.2.0", commit=COMMIT_A)
    name_dup_fixture = build_fixture(
        release_pages=[[release_json(12, "app-v0.1.0")]],
        assets_map={12: assets_triple(2)},
        asset_data={2: name_dup_meta, 3: HIST_APK, 4: HIST_SUMS})
    name_dup_manifest = {"releases": [manifest_entry(
        "app-v0.1.0", 2, "0.2.0", commit=COMMIT_A, meta_sha=sha256_hex(name_dup_meta))]}
    results.append(run_fixture(
        "负例: versionName 未变",
        name_dup_fixture, name_dup_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="已出现过"))

    # tag 与 versionName 不一致
    results.append(run_fixture(
        "负例: tag 与 versionName 不一致",
        hist_fixture(), hist_manifest, "app-v0.9.9", 3, "0.2.0",
        expect_keyword="tag 与 versionName 不一致"))

    # tag 提交不一致
    results.append(run_fixture(
        "负例: tag 提交不一致",
        build_fixture(tag_ref_commit=COMMIT_C,
                      release_pages=[[release_json(11, "app-v0.1.0")]],
                      assets_map={11: assets_triple(1)},
                      asset_data={1: hist_meta, 2: HIST_APK, 3: HIST_SUMS}),
        hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="构建提交"))

    # 证书指纹错误（历史 meta 中指纹格式非法）
    bad_cert_meta = meta_bytes("app-v0.1.0", 2, "0.1.0", cert=CERT_BAD)
    bad_cert_fixture = build_fixture(
        release_pages=[[release_json(11, "app-v0.1.0")]],
        assets_map={11: assets_triple(1)},
        asset_data={1: bad_cert_meta, 2: HIST_APK, 3: HIST_SUMS})
    bad_cert_manifest = {"releases": [manifest_entry(
        "app-v0.1.0", 2, "0.1.0", cert=CERT_BAD, meta_sha=sha256_hex(bad_cert_meta))]}
    results.append(run_fixture(
        "负例: 证书指纹错误",
        bad_cert_fixture, bad_cert_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="证书指纹"))

    # 新版本证书指纹错误（CLI 传入非法指纹）
    results.append(run_fixture(
        "负例: 新版本证书指纹格式错误",
        hist_fixture(), hist_manifest, "app-v0.2.0", 3, "0.2.0",
        cert=CERT_BAD, expect_keyword="证书指纹"))

    # 包名不符（历史 meta 包名错误）
    bad_pkg_meta = meta_bytes("app-v0.1.0", 2, "0.1.0", package="com.other.app")
    bad_pkg_fixture = build_fixture(
        release_pages=[[release_json(11, "app-v0.1.0")]],
        assets_map={11: assets_triple(1)},
        asset_data={1: bad_pkg_meta, 2: HIST_APK, 3: HIST_SUMS})
    bad_pkg_manifest = {"releases": [manifest_entry(
        "app-v0.1.0", 2, "0.1.0", package="com.other.app", meta_sha=sha256_hex(bad_pkg_meta))]}
    results.append(run_fixture(
        "负例: 历史包名不符",
        bad_pkg_fixture, bad_pkg_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="packageName"))

    # 包名不符（新版本包名错误）
    results.append(run_fixture(
        "负例: 新版本包名不符",
        hist_fixture(), hist_manifest, "app-v0.2.0", 3, "0.2.0",
        package="com.other.app", expect_keyword="包名不符"))

    # 历史 Release 缺 meta 资产
    results.append(run_fixture(
        "负例: 缺 release-meta.json 资产",
        build_fixture(release_pages=[[release_json(11, "app-v0.1.0")]],
                      assets_map={11: []}, asset_data={}),
        hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="缺少 release-meta.json"))

    # 历史 Release 缺 APK 资产
    results.append(run_fixture(
        "负例: 缺 app-release.apk 资产",
        build_fixture(release_pages=[[release_json(11, "app-v0.1.0")]],
                      assets_map={11: [assets_triple(1)[0]]},
                      asset_data={1: hist_meta}),
        hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="缺少 app-release.apk"))

    # 仓库清单缺条目（API 有 app-v0.1.0，清单为空 ⇒ 缺条目 + 集合不等）
    results.append(run_fixture(
        "负例: 仓库清单缺条目",
        hist_fixture(), empty_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="缺少条目"))

    # 仓库清单集合不等（清单多出 API 没有的 tag）
    extra_manifest = {"releases": [
        manifest_entry("app-v0.1.0", 2, "0.1.0", commit=COMMIT_A, meta_sha=hist_sha),
        manifest_entry("app-v0.0.9", 1, "0.0.9", commit=COMMIT_A, meta_sha=hist_sha),
    ]}
    results.append(run_fixture(
        "负例: 清单集合不等（多出条目）",
        hist_fixture(), extra_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="集合"))

    # meta JSON 格式错
    results.append(run_fixture(
        "负例: meta JSON 格式错",
        build_fixture(release_pages=[[release_json(11, "app-v0.1.0")]],
                      assets_map={11: assets_triple(1)},
                      asset_data={1: b"{ this is not json", 2: HIST_APK, 3: HIST_SUMS}),
        hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="JSON"))

    # meta 缺字段
    missing_field = json.dumps({"versionCode": 2, "versionName": "0.1.0",
                                "tag": "app-v0.1.0", "certSha256": CERT_OK,
                                "packageName": PACKAGE_NAME}, sort_keys=True).encode("utf-8")
    results.append(run_fixture(
        "负例: meta 缺 commit 字段",
        build_fixture(release_pages=[[release_json(11, "app-v0.1.0")]],
                      assets_map={11: assets_triple(1)},
                      asset_data={1: missing_field, 2: HIST_APK, 3: HIST_SUMS}),
        hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="字段"))

    # 资产 SHA256 不符（清单 metaSha256 与资产字节不一致 ⇒ 资产被替换）
    results.append(run_fixture(
        "负例: 资产 SHA256 不符",
        hist_fixture(),
        {"releases": [manifest_entry(
            "app-v0.1.0", 2, "0.1.0", commit=COMMIT_A,
            meta_sha=sha256_hex(b"tampered-bytes"))]},
        "app-v0.2.0", 3, "0.2.0",
        expect_keyword="SHA256"))

    # 清单条目格式错（metaSha256 非十六进制）
    bad_entry_manifest = {"releases": [dict(
        manifest_entry("app-v0.1.0", 2, "0.1.0", commit=COMMIT_A, meta_sha=hist_sha),
        metaSha256="not-hex")]}
    results.append(run_fixture(
        "负例: 清单条目格式错误",
        hist_fixture(), bad_entry_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="清单条目"))

    # ---- 新增负例：APK / SHA256SUMS.txt 资产完整性 + meta 与 tag_name 一致性 ----

    # APK 资产被单独替换（实际 SHA256 与清单 apkSha256 不符）
    apk_swap_fixture = build_fixture(
        release_pages=[[release_json(11, "app-v0.1.0")]],
        assets_map={11: assets_triple(1)},
        asset_data={1: hist_meta, 2: b"PK\x03\x04 tampered apk bytes", 3: HIST_SUMS})
    results.append(run_fixture(
        "负例: APK 资产被单独替换",
        apk_swap_fixture, hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="apkSha256"))

    # SHA256SUMS.txt 资产被单独替换（实际 SHA256 与清单 checksumsSha256 不符）
    sums_swap_fixture = build_fixture(
        release_pages=[[release_json(11, "app-v0.1.0")]],
        assets_map={11: assets_triple(1)},
        asset_data={1: hist_meta, 2: HIST_APK, 3: b"tampered checksum list"})
    results.append(run_fixture(
        "负例: SHA256SUMS.txt 被替换",
        sums_swap_fixture, hist_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="checksumsSha256"))

    # meta.tag 与 Release tag_name 不一致（meta 整体被替换但清单 metaSha256 同步改）
    wrong_tag_meta = meta_bytes("app-v9.9.9", 2, "0.1.0", commit=COMMIT_A)
    wrong_tag_fixture = build_fixture(
        release_pages=[[release_json(11, "app-v0.1.0")]],
        assets_map={11: assets_triple(1)},
        asset_data={1: wrong_tag_meta, 2: HIST_APK, 3: HIST_SUMS})
    wrong_tag_manifest = {"releases": [manifest_entry(
        "app-v0.1.0", 2, "0.1.0", commit=COMMIT_A, meta_sha=sha256_hex(wrong_tag_meta))]}
    results.append(run_fixture(
        "负例: meta.tag 与 tag_name 不一致",
        wrong_tag_fixture, wrong_tag_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="meta.tag"))

    # meta.versionName 与 tag 不一致
    wrong_name_meta = meta_bytes("app-v0.1.0", 2, "9.9.9", commit=COMMIT_A)
    wrong_name_fixture = build_fixture(
        release_pages=[[release_json(11, "app-v0.1.0")]],
        assets_map={11: assets_triple(1)},
        asset_data={1: wrong_name_meta, 2: HIST_APK, 3: HIST_SUMS})
    wrong_name_manifest = {"releases": [manifest_entry(
        "app-v0.1.0", 2, "9.9.9", commit=COMMIT_A, meta_sha=sha256_hex(wrong_name_meta))]}
    results.append(run_fixture(
        "负例: meta.versionName 与 tag 不一致",
        wrong_name_fixture, wrong_name_manifest, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="meta.versionName"))

    # 清单条目缺 apkSha256 字段
    miss_apk_entry = dict(
        manifest_entry("app-v0.1.0", 2, "0.1.0", commit=COMMIT_A, meta_sha=hist_sha))
    del miss_apk_entry["apkSha256"]
    results.append(run_fixture(
        "负例: 清单缺 apkSha256 字段",
        hist_fixture(), {"releases": [miss_apk_entry]}, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="apkSha256"))

    # 清单条目缺 checksumsSha256 字段
    miss_sums_entry = dict(
        manifest_entry("app-v0.1.0", 2, "0.1.0", commit=COMMIT_A, meta_sha=hist_sha))
    del miss_sums_entry["checksumsSha256"]
    results.append(run_fixture(
        "负例: 清单缺 checksumsSha256 字段",
        hist_fixture(), {"releases": [miss_sums_entry]}, "app-v0.2.0", 3, "0.2.0",
        expect_keyword="checksumsSha256"))

    ok = sum(1 for r in results if r)
    total = len(results)
    print("selftest: %d/%d 夹具通过" % (ok, total))
    return 0 if ok == total else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
