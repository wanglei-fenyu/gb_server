#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""service_catalog.py — 读取 tools/services.json（服务目录），给 quick_start / gen_deploy / server_panel 共用。

services.json 是工具链对「服务类型」的唯一事实源：
  name / title / category   服务名、面板显示名、面板左列分类
  app_type / kind / exe     连续 APP_TYPE、cpp|go、可执行文件名（不带 .exe）
  kinds                     该服务监听的端点类别（tcp / http / admin / go_http）
  grouped                   true 表示启动时要声明组号 -g（game / gateway）；组号与权重由布局生成
  watch_groups_of           可选的兼容字段：这些服务分组变化时本服务需重启；当前实时 etcd
                            发现下没有服务需要，留空即可（见 tools/README.md）

数组顺序就是启动顺序（也是面板左列、添加弹窗里的顺序）。
新增服务类型时在这里加一条，再同步 resource/config/config.yml 的 service_types，三个工具自动认识。
"""
from __future__ import annotations

import json
import re
from pathlib import Path

CATALOG_PATH = Path(__file__).resolve().with_name("services.json")
ALLOWED_KINDS = ("tcp", "kcp", "http", "admin", "go_http")
MAX_APP_TYPE = 64
NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_-]*$")
EXE_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]*$")


class CatalogError(Exception):
    pass


def load_catalog(path: Path | None = None) -> dict:
    """读取并校验 services.json，返回归一化后的目录。"""
    path = Path(path) if path else CATALOG_PATH
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except OSError as e:
        raise CatalogError(f"读不到服务目录 {path}: {e}") from e
    except ValueError as e:
        raise CatalogError(f"{path} 不是合法 JSON: {e}") from e
    if not isinstance(raw, dict):
        raise CatalogError(f"{path} 顶层必须是对象")

    items = raw.get("services")
    if not isinstance(items, list) or not items:
        raise CatalogError(f"{path} 缺少 services 数组")
    max_id = raw.get("max_instance_id", 100)
    if isinstance(max_id, bool) or not isinstance(max_id, int) or not 1 <= max_id <= 100:
        raise CatalogError(f"{path}: max_instance_id 必须是 1..100 的整数")

    services: dict[str, dict] = {}
    order: list[str] = []
    categories: list[str] = []
    for idx, item in enumerate(items):
        where = f"{path.name} services[{idx}]"
        if not isinstance(item, dict):
            raise CatalogError(f"{where} 必须是对象")
        name = str(item.get("name", "")).strip()
        if not NAME_RE.match(name):
            raise CatalogError(f"{where}: name 只能用字母、数字、下划线、短横线，且以字母或下划线开头，实际 {name!r}")
        if name in services:
            raise CatalogError(f"{where}: 服务名 {name!r} 重复")
        where = f"{path.name} services[{idx}] ({name})"

        app_type = item.get("app_type")
        if isinstance(app_type, bool) or not isinstance(app_type, int):
            raise CatalogError(f"{where}: app_type 必须是整数")
        if not 1 <= app_type <= MAX_APP_TYPE:
            raise CatalogError(f"{where}: app_type={app_type} 超出 1..{MAX_APP_TYPE}")
        dup = next((n for n, s in services.items() if s["app_type"] == app_type), None)
        if dup:
            raise CatalogError(f"{where}: app_type={app_type} 已被 {dup} 占用")

        kind = item.get("kind")
        if kind not in ("cpp", "go"):
            raise CatalogError(f"{where}: kind 只能是 cpp 或 go，实际 {kind!r}")
        exe = str(item.get("exe", "")).strip()
        if not EXE_RE.match(exe):
            raise CatalogError(f"{where}: exe 必须是可执行文件名（不带目录和 .exe），实际 {exe!r}")

        kinds = item.get("kinds")
        if not isinstance(kinds, list) or not kinds:
            raise CatalogError(f"{where}: kinds 必须是非空数组（tcp / kcp / http / admin / go_http）")
        clean_kinds: list[str] = []
        for k in kinds:
            if k not in ALLOWED_KINDS:
                raise CatalogError(f"{where}: 未知端点类别 {k!r}，可选: {', '.join(ALLOWED_KINDS)}")
            if k in clean_kinds:
                raise CatalogError(f"{where}: kinds 里 {k!r} 重复")
            clean_kinds.append(k)

        grouped = item.get("grouped", False)
        if not isinstance(grouped, bool):
            raise CatalogError(f"{where}: grouped 只能是 true / false")
        watch = item.get("watch_groups_of", [])
        if not isinstance(watch, list) or any(not isinstance(x, str) for x in watch):
            raise CatalogError(f"{where}: watch_groups_of 必须是服务名数组")

        title = item.get("title") or name
        category = item.get("category") or "其它"
        if not isinstance(title, str) or not isinstance(category, str):
            raise CatalogError(f"{where}: title / category 必须是字符串")

        services[name] = {
            "name": name,
            "title": title,
            "category": category,
            "app_type": app_type,
            "kind": kind,
            "exe": exe,
            "kinds": clean_kinds,
            "grouped": grouped,
            "watch_groups_of": list(watch),
        }
        order.append(name)
        if category not in categories:
            categories.append(category)

    grouped_names = [n for n in order if services[n]["grouped"]]
    for name in order:
        for ref in services[name]["watch_groups_of"]:
            if ref == name:
                raise CatalogError(f"{path.name}: {name} 的 watch_groups_of 不能填自己")
            if ref not in services:
                raise CatalogError(f"{path.name}: {name} 的 watch_groups_of 引用了不存在的服务 {ref!r}")
            if ref not in grouped_names:
                raise CatalogError(f"{path.name}: {name} 的 watch_groups_of 引用了不参与分组的服务 {ref!r}")

    return {
        "path": str(path),
        "max_instance_id": max_id,
        "order": order,
        "services": services,
        "group_keys": grouped_names,
        "categories": categories,
    }
