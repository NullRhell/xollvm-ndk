#!/usr/bin/env python3
"""Embed and verify a portable xOLLVM watermark section in a linked binary.

The watermark is metadata, not a cryptographic signature or tamper-proof proof
of authorship. Keep signing keys and authoritative build records outside binaries.
"""
from __future__ import annotations

import argparse
import json
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

MAGIC = b"XOLW"
FORMAT_VERSION = 1
SECTION = ".xollvm"
HEADER = struct.Struct("<4sHI")


def encode_payload(metadata: dict[str, Any]) -> bytes:
    raw = json.dumps(metadata, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    return HEADER.pack(MAGIC, FORMAT_VERSION, len(raw)) + raw


def decode_payload(payload: bytes) -> dict[str, Any]:
    if len(payload) < HEADER.size:
        raise ValueError("seção de watermark truncada")
    magic, version, length = HEADER.unpack_from(payload)
    if magic != MAGIC:
        raise ValueError("assinatura XOLW não encontrada")
    if version != FORMAT_VERSION:
        raise ValueError(f"versão de watermark não suportada: {version}")
    if length != len(payload) - HEADER.size:
        raise ValueError("comprimento do watermark inválido")
    value = json.loads(payload[HEADER.size:].decode("utf-8"))
    if not isinstance(value, dict):
        raise ValueError("metadados do watermark não são um objeto JSON")
    return value


def run_objcopy(objcopy: str, args: list[str]) -> None:
    try:
        subprocess.run(
            [objcopy, *args], check=True, text=True,
            capture_output=True,
        )
    except FileNotFoundError as exc:
        raise RuntimeError(f"objcopy não encontrado: {objcopy}") from exc
    except subprocess.CalledProcessError as exc:
        detail = (exc.stderr or exc.stdout or "").strip()
        suffix = f": {detail}" if detail else ""
        raise RuntimeError(
            f"objcopy falhou (código {exc.returncode}){suffix}"
        ) from exc


def extract(binary: Path, objcopy: str) -> dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="xollvm-watermark-") as tmp:
        section_file = Path(tmp) / "watermark.bin"
        run_objcopy(objcopy, [f"--dump-section={SECTION}={section_file}", str(binary)])
        return decode_payload(section_file.read_bytes())


def _missing_section_error(detail: str) -> bool:
    text = detail.lower()
    return any(
        marker in text
        for marker in (
            "not found",
            "does not exist",
            "can't dump section",
            "cannot dump section",
            "no section",
        )
    )


def section_exists(binary: Path, objcopy: str) -> bool:
    """Return True when `.xollvm` is already present.

    llvm-objcopy --add-section succeeds even when the section already exists
    and appends a duplicate. GNU objcopy --dump-section can also report a
    missing section with exit code 0. Probe by whether the dump output file
    is created, and keep genuine objcopy failures visible.
    """
    with tempfile.TemporaryDirectory(prefix="xollvm-watermark-") as tmp:
        section_file = Path(tmp) / "watermark.bin"
        try:
            completed = subprocess.run(
                [objcopy, f"--dump-section={SECTION}={section_file}", str(binary)],
                check=False,
                text=True,
                capture_output=True,
            )
        except FileNotFoundError as exc:
            raise RuntimeError(f"objcopy não encontrado: {objcopy}") from exc
        if section_file.is_file():
            return True
        detail = (completed.stderr or completed.stdout or "").strip()
        if completed.returncode == 0 or _missing_section_error(detail):
            return False
        suffix = f": {detail}" if detail else ""
        raise RuntimeError(f"objcopy falhou (código {completed.returncode}){suffix}")


def embed(binary: Path, objcopy: str, metadata: dict[str, Any]) -> None:
    if not binary.is_file():
        raise FileNotFoundError(binary)
    if section_exists(binary, objcopy):
        raise ValueError(f"o binário já contém a seção {SECTION}")
    with tempfile.TemporaryDirectory(prefix="xollvm-watermark-") as tmp:
        payload_file = Path(tmp) / "watermark.bin"
        payload_file.write_bytes(encode_payload(metadata))
        run_objcopy(objcopy, [f"--add-section={SECTION}={payload_file}", str(binary)])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Incorporar/verificar watermark xOLLVM em binários linkados.")
    parser.add_argument("--objcopy", default=shutil.which("llvm-objcopy") or shutil.which("llvm-objcopy-21") or shutil.which("objcopy"),
                        help="caminho para llvm-objcopy (preferível) ou objcopy compatível")
    sub = parser.add_subparsers(dest="command", required=True)
    p_embed = sub.add_parser("embed", help="adiciona uma seção .xollvm ao binário")
    p_embed.add_argument("binary", type=Path)
    p_embed.add_argument("--id", required=True, help="identificador do watermark/build")
    p_embed.add_argument("--project", default="xOLLVM")
    p_embed.add_argument("--version", default="1")
    p_verify = sub.add_parser("verify", help="lê e valida a seção .xollvm")
    p_verify.add_argument("binary", type=Path)
    args = parser.parse_args(argv)
    try:
        if not args.objcopy:
            raise RuntimeError("llvm-objcopy/objcopy não encontrado; instale LLVM ou informe --objcopy")
        if args.command == "embed":
            if not args.id.strip():
                raise ValueError("--id não pode ser vazio")
            if len(args.id.encode("utf-8")) > 256:
                raise ValueError("--id aceita no máximo 256 bytes UTF-8")
            if len(args.project.encode("utf-8")) > 128 or len(args.version.encode("utf-8")) > 128:
                raise ValueError("--project e --version aceitam no máximo 128 bytes UTF-8")
            metadata = {"format": "xollvm-watermark", "format_version": FORMAT_VERSION,
                        "project": args.project, "watermark_id": args.id, "project_version": args.version}
            embed(args.binary, args.objcopy, metadata)
            print(f"Watermark {args.id!r} incorporado em {args.binary}")
        else:
            metadata = extract(args.binary, args.objcopy)
            if metadata.get("format") != "xollvm-watermark":
                raise ValueError("a seção existe, mas não é um watermark xOLLVM válido")
            print(json.dumps(metadata, indent=2, ensure_ascii=False, sort_keys=True))
        return 0
    except (OSError, ValueError, RuntimeError, json.JSONDecodeError) as exc:
        print(f"erro: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
