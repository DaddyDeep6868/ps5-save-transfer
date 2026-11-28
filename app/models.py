from __future__ import annotations

import re
from typing import Literal

from pydantic import BaseModel, Field, field_validator

HEX16_RE = re.compile(r"^[0-9a-fA-F]{16}$")
HEX8_RE = re.compile(r"^[0-9a-fA-F]{8}$")
PPSA_RE = re.compile(r"^PPSA\d{5}$")


def normalize_account_hex(value: str) -> str:
    cleaned = value.strip().lower()
    if cleaned.startswith("0x"):
        cleaned = cleaned[2:]
    if HEX16_RE.fullmatch(cleaned):
        return cleaned
    if cleaned.isdigit() and len(cleaned) != 16:
        num = int(cleaned, 10)
        if 0 <= num < (1 << 64):
            return f"{num:016x}"
    raise ValueError("Account ID must be 16 hexadecimal characters or a decimal PSN Account ID")


def normalize_optional_account_hex(value: str) -> str:
    cleaned = value.strip().lower()
    if not cleaned:
        return ""
    if cleaned.startswith("0x"):
        cleaned = cleaned[2:]
    if HEX16_RE.fullmatch(cleaned):
        return cleaned
    if cleaned.isdigit() and len(cleaned) != 16:
        num = int(cleaned, 10)
        if 0 <= num < (1 << 64):
            return f"{num:016x}"
    raise ValueError("Account ID must be empty, 16 hexadecimal characters, or a decimal PSN Account ID")


def normalize_ppsa(value: str) -> str:
    cleaned = value.strip().upper()
    if not PPSA_RE.fullmatch(cleaned):
        raise ValueError("Title ID must match PPSA##### (e.g. PPSA01547)")
    return cleaned


def normalize_optional_uid(value: str) -> str:
    cleaned = value.strip().lower()
    if not cleaned:
        return ""
    if not HEX8_RE.fullmatch(cleaned):
        raise ValueError("User ID must be empty or 8 hexadecimal characters")
    return cleaned


class StockConfig(BaseModel):
    ip: str = ""
    host_id: str = ""
    name: str = ""
    firmware: str = ""
    account_id_hex: str = "5198e6c7ffcf1132"
    user_id_hex: str = ""
    hardware_id: int = Field(default=0, ge=0, le=3)

    @field_validator("account_id_hex")
    @classmethod
    def _val_account_id(cls, v: str) -> str:
        return normalize_optional_account_hex(v)

    @field_validator("user_id_hex")
    @classmethod
    def _val_uid(cls, v: str) -> str:
        return normalize_optional_uid(v)


class ModdedConfig(BaseModel):
    ip: str = ""
    savemgr_port: int = Field(default=8082, ge=1, le=65535)
    loader_port: int = Field(default=9021, ge=1, le=65535)
    ppr_port: int = Field(default=9022, ge=1, le=65535)
    save_port: int = Field(default=9023, ge=1, le=65535)
    account_id_hex: str = "2ce94b4d2e264c29"
    user_id_hex: str = ""

    @field_validator("account_id_hex")
    @classmethod
    def _val_account_id(cls, v: str) -> str:
        return normalize_optional_account_hex(v)

    @field_validator("user_id_hex")
    @classmethod
    def _val_uid(cls, v: str) -> str:
        return normalize_optional_uid(v)


class GamePair(BaseModel):
    id: str
    label: str
    stock_title_id: str
    modded_title_id: str

    @field_validator("stock_title_id", "modded_title_id")
    @classmethod
    def _val_tid(cls, v: str) -> str:
        return normalize_ppsa(v)


class AppConfig(BaseModel):
    stock: StockConfig = Field(default_factory=StockConfig)
    modded: ModdedConfig = Field(default_factory=ModdedConfig)
    game_pairs: list[GamePair] = Field(default_factory=list)
    keep_last_confirmed: int = Field(default=1, ge=0, le=10)
    upload_display_name: str = Field(default="PS5SaveTransfer", min_length=1, max_length=32)

    @field_validator("upload_display_name")
    @classmethod
    def _val_display_name(cls, v: str) -> str:
        cleaned = v.strip()
        if not cleaned or len(cleaned.encode("ascii", errors="strict")) > 32:
            raise ValueError("Upload display name must be 1-32 printable ASCII characters")
        if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in cleaned):
            raise ValueError("Upload display name contains control characters")
        return cleaned


class BackupFileEntry(BaseModel):
    name: str
    size: int
    sha256: str


class BackupManifest(BaseModel):
    id: str
    direction: Literal["stock_to_modded", "modded_to_stock"]
    created_at: str
    confirmed_at: str | None = None
    src_title_id: str
    dst_title_id: str
    src_account_hex: str
    dst_account_hex: str
    target_console: Literal["stock", "modded"]
    target_existed: bool = False
    status: Literal[
        "in_progress",
        "pending_confirmation",
        "confirmed",
        "failed",
        "reverted",
    ] = "in_progress"
    error: str | None = None
    source_files: list[BackupFileEntry] = Field(default_factory=list)
    target_files: list[BackupFileEntry] = Field(default_factory=list)


class TransferRequest(BaseModel):
    direction: Literal["stock_to_modded", "modded_to_stock"]
    stock_title_id: str
    modded_title_id: str
    skip_stock_backup: bool = False

    @field_validator("stock_title_id", "modded_title_id")
    @classmethod
    def _val_tid(cls, v: str) -> str:
        return normalize_ppsa(v)


class RevertRequest(BaseModel):
    bundle_id: str


class GamePairCreate(BaseModel):
    label: str = Field(min_length=1, max_length=80)
    stock_title_id: str
    modded_title_id: str

    @field_validator("stock_title_id", "modded_title_id")
    @classmethod
    def _val_tid(cls, v: str) -> str:
        return normalize_ppsa(v)


class AccountDetectPathRequest(BaseModel):
    path: str = Field(min_length=1, max_length=1024)


class SelectStockEntryRequest(BaseModel):
    stock_title_id: str
    modded_title_id: str
    entry_id: int = Field(ge=0)

    @field_validator("stock_title_id", "modded_title_id")
    @classmethod
    def _val_tid(cls, v: str) -> str:
        return normalize_ppsa(v)


class PairStockRequest(BaseModel):
    stock_ip: str = ""
    host_id: str = ""
    system_version: str = ""
