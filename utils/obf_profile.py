#!/usr/bin/env python3
"""Seletor determinístico de funções e gerador de flags de perfil do xOLLVM.

Entrada: JSON Lines emitido por `opt -passes=obf-metrics`.
Saída: flags -mllvm para aplicar -obf-default somente a nomes exatos selecionados.
"""
from __future__ import annotations

import argparse
import json
import math
import shlex
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
PROFILE_FILE = ROOT / "profiles" / "compilation-profiles.json"


def load_profiles(path: Path = PROFILE_FILE) -> dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1:
        raise ValueError("versão de esquema de perfis não suportada")
    return data


def read_metrics(path: Path) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for line_no, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            continue
        try:
            item = json.loads(line)
        except json.JSONDecodeError as exc:
            raise ValueError(f"JSON inválido na linha {line_no}: {exc}") from exc
        if not isinstance(item, dict) or not isinstance(item.get("function"), str):
            raise ValueError(f"registro sem campo 'function' na linha {line_no}")
        rows.append(item)
    return rows


def _number(row: dict[str, Any], key: str) -> float:
    value = row.get(key, 0)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return 0.0
    if not math.isfinite(float(value)):
        return 0.0
    return max(0.0, float(value))


def score_function(row: dict[str, Any], scoring: dict[str, Any]) -> float:
    weights = scoring["weights"]
    scales = scoring["normalizers"]
    features = {
        "insts": _number(row, "insts"),
        "blocks": _number(row, "blocks"),
        "cyclomatic": _number(row, "cyclomatic"),
        "branches": _number(row, "branches"),
        "calls": _number(row, "calls"),
        "memory": _number(row, "loads") + _number(row, "stores"),
        "switches": _number(row, "switches"),
    }
    total_weight = sum(float(w) for w in weights.values())
    if total_weight <= 0:
        return 0.0
    score = sum(
        float(weights[key]) * min(features[key] / max(1.0, float(scales[key])), 1.0)
        for key in weights
    ) / total_weight
    return round(score, 6)


def select_functions(rows: list[dict[str, Any]], profile: dict[str, Any],
                     scoring: dict[str, Any]) -> list[dict[str, Any]]:
    prefixes = tuple(scoring.get("exclude_generated_prefixes", []))
    selected: list[dict[str, Any]] = []
    min_score = float(profile["min_score"])
    max_insts = int(profile["max_function_insts"])
    max_blocks = int(profile["max_function_blocks"])
    exclude_eh = bool(scoring.get("exclude_eh", True))
    exclude_callbr = bool(scoring.get("exclude_callbr", True))

    seen: set[str] = set()
    for row in rows:
        name = row["function"]
        if name in seen:
            continue
        seen.add(name)
        if not name or name.startswith(prefixes) or "," in name:
            continue
        if _number(row, "insts") <= 0 or _number(row, "insts") > max_insts:
            continue
        if _number(row, "blocks") <= 0 or _number(row, "blocks") > max_blocks:
            continue
        if exclude_eh and _number(row, "invokes") > 0:
            continue
        if exclude_callbr and _number(row, "callbrs") > 0:
            continue
        score = score_function(row, scoring)
        if score < min_score:
            continue
        selected.append({"function": name, "score": score,
                         "insts": int(_number(row, "insts")),
                         "blocks": int(_number(row, "blocks"))})

    selected.sort(key=lambda item: (-item["score"], item["function"]))
    return selected[:int(profile["max_selected"])]


def build_flags(profile_name: str, profile: dict[str, Any],
                selected: list[dict[str, Any]]) -> list[str]:
    if not selected:
        return []
    names = ",".join(item["function"] for item in selected)
    if len(names) > 6000:
        raise ValueError(
            "allow-list excede 6000 caracteres; reduza max_selected no perfil "
            "para evitar limites de linha de comando do Windows"
        )
    return [
        "-mllvm", f"-obf-default={profile['default_spec']}",
        "-mllvm", f"-obf-include={names}",
        "-mllvm", f"-obf-ir-budget-multiplier={profile['budget_multiplier']}",
        "-mllvm", f"-obf-ir-budget-max={profile['budget_max']}",
        "-mllvm", f"-obf-max-function-insts={profile['max_function_insts']}",
        "-mllvm", f"-obf-max-function-blocks={profile['max_function_blocks']}",
    ]


def self_test() -> None:
    scoring = load_profiles()["scoring"]
    profile = {
        "min_score": 0.1, "max_function_insts": 1000,
        "max_function_blocks": 100, "max_selected": 2,
    }
    rows = [
        {"function": "small", "insts": 3, "blocks": 1, "cyclomatic": 1},
        {"function": "critical", "insts": 180, "blocks": 18, "cyclomatic": 14,
         "branches": 20, "calls": 8, "loads": 10, "stores": 8},
        {"function": "eh_function", "insts": 220, "blocks": 20, "cyclomatic": 15,
         "invokes": 1, "branches": 20},
        {"function": "second", "insts": 120, "blocks": 12, "cyclomatic": 8,
         "branches": 10},
        {"function": "__vm_generated", "insts": 300, "blocks": 30, "cyclomatic": 20},
    ]
    result = select_functions(rows, profile, scoring)
    names = [item["function"] for item in result]
    assert "critical" in names, names
    assert "eh_function" not in names, names
    assert "__vm_generated" not in names, names
    assert len(names) == 2, names
    assert result == select_functions(rows, profile, scoring), "seleção não determinística"
    print("OK: seletor determinístico, limite de seleção e exclusões EH/geradas.")


def main() -> int:
    parser = argparse.ArgumentParser(description="Seleciona funções para perfis xOLLVM.")
    parser.add_argument("--profile", choices=sorted(load_profiles()["profiles"]),
                        default="balanced")
    parser.add_argument("--metrics", type=Path, help="JSONL produzido por -passes=obf-metrics")
    parser.add_argument("--profiles", action="store_true", help="Lista os perfis disponíveis")
    parser.add_argument("--format", choices=("shell", "powershell", "json"), default="shell")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return 0
    data = load_profiles()
    if args.profiles:
        for name, item in data["profiles"].items():
            print(f"{name}: {item['description']}")
        return 0
    if not args.metrics:
        parser.error("--metrics é obrigatório, exceto com --profiles ou --self-test")

    profile = data["profiles"][args.profile]
    rows = read_metrics(args.metrics)
    selected = select_functions(rows, profile, data["scoring"])
    flags = build_flags(args.profile, profile, selected)

    if args.format == "json":
        print(json.dumps({
            "profile": args.profile,
            "description": profile["description"],
            "selected_count": len(selected),
            "selected": selected,
            "clang_args": flags,
        }, ensure_ascii=False, indent=2))
    elif flags and args.format == "powershell":
        quoted = [("'" + item.replace("'", "''") + "'") for item in flags]
        print("$ObfProfileArgs = @(" + ", ".join(quoted) + ")")
    elif flags:
        print(shlex.join(flags))
    else:
        print("# Nenhuma função atingiu os critérios; nenhuma flag foi gerada.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
