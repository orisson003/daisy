"""Mac-side Steam ownership provisioning & live helper for DAISY iOS / iPadOS builds.

Usage:
  # Verify ownership once on your Mac and write SteamProfile.plist for offline Keychain play:
  python3 tools/steam_ios_helper.py --app-id <APPID> --out-dir build/MyGame/helper --provision

  # Or prepare TLS-pinned Wi-Fi pairing and serve live verification over LAN:
  python3 tools/steam_ios_helper.py --app-id <APPID> --out-dir build/MyGame/helper --prepare-wifi
  python3 tools/steam_ios_helper.py --app-id <APPID> --out-dir build/MyGame/helper --wifi
"""
import argparse
import base64
from collections import deque
import ctypes
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import time
from uuid import UUID

SDK = Path.home() / (
    "Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/"
    "Frameworks/Steam Helper.app/Contents/MacOS/libsteam_api.dylib"
)
REMOTE = "Documents/DaisySteam"
OPS = {
    "restart", "init", "client", "client020", "hook-on", "hook-off",
    "user-handle", "user", "user023", "logged-on", "apps", "apps008",
    "launch-command", "input", "input006", "input-init-auto",
    "input-init-manual", "steam-id", "finished",
}
WarningHook = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)


def make_validator(app_id):
    def valid_request(doc):
        try:
            return (
                isinstance(doc, dict)
                and all(str(UUID(doc[k])) == doc[k] for k in ("session", "request"))
                and doc["op"] in OPS
                and doc["app_id"] == app_id
                and 0 < doc["expires"] - time.time() <= 185
            )
        except (ValueError, KeyError, TypeError, AttributeError):
            return False
    return valid_request


class MacSteam:
    def __init__(self, app_id, sdk_path=SDK):
        self.app_id = app_id
        if not Path(sdk_path).is_file():
            raise RuntimeError(f"Steam for Mac SDK not found at {sdk_path}. Install and sign in to Steam on this Mac.")
        self.lib = ctypes.CDLL(str(sdk_path))
        self.initialized = False
        self.restart = self.bind("SteamAPI_RestartAppIfNecessary", ctypes.c_bool, ctypes.c_uint32)
        self.init = self.bind("SteamAPI_InitFlat", ctypes.c_int, ctypes.c_void_p)
        self.utils = self.bind("SteamAPI_SteamUtils_v011", ctypes.c_void_p)
        self.get_id = self.bind("SteamAPI_ISteamUtils_GetAppID", ctypes.c_uint32, ctypes.c_void_p)
        self.create_interface = self.bind("SteamInternal_CreateInterface", ctypes.c_void_p, ctypes.c_char_p)
        self.get_user = self.bind("SteamAPI_GetHSteamUser", ctypes.c_int32)
        self.find_user = self.bind("SteamInternal_FindOrCreateUserInterface", ctypes.c_void_p, ctypes.c_int32, ctypes.c_char_p)
        self.client = self.user = self.apps = self.input = None
        self.input_started = False
        self.current_user = self.bind("SteamAPI_SteamUser_v024", ctypes.c_void_p)
        self.get_steam_id = self.bind("SteamAPI_ISteamUser_GetSteamID", ctypes.c_uint64, ctypes.c_void_p)
        self.subscribed_app = self.bind("SteamAPI_ISteamApps_BIsSubscribedApp", ctypes.c_bool, ctypes.c_void_p, ctypes.c_uint32)
        self.app_owner = self.bind("SteamAPI_ISteamApps_GetAppOwner", ctypes.c_uint64, ctypes.c_void_p)
        self.free_weekend = self.bind("SteamAPI_ISteamApps_BIsSubscribedFromFreeWeekend", ctypes.c_bool, ctypes.c_void_p)
        self.warnings = deque(maxlen=8)
        self.hook = WarningHook(self.record_warning)
        self.hook_active = False
        self.shutdown = self.bind("SteamAPI_Shutdown", None)

    def bind(self, name, result, *args):
        f = getattr(self.lib, name)
        f.restype, f.argtypes = result, list(args)
        return f

    def initialize(self):
        msg = ctypes.create_string_buffer(1024)
        code = self.init(msg)
        if code:
            raise RuntimeError(f"Steam initialization failed ({code}): {msg.value.decode(errors='replace').strip()}")
        self.initialized = True
        utils = self.utils()
        if not utils:
            raise RuntimeError("Steam initialized but returned no utilities interface.")
        actual = self.get_id(utils)
        if actual != self.app_id:
            raise RuntimeError(f"Steam returned app ID {actual}; expected {self.app_id}.")
        return {"initialized": True, "app_id": actual}

    def record_warning(self, severity, message):
        data = base64.b64encode((message or b"")[:480]).decode("ascii")
        self.warnings.append([severity, data])

    def drain_warnings(self):
        return [self.warnings.popleft() for _ in range(len(self.warnings))]

    @staticmethod
    def method(obj, slot, result, *args):
        table = ctypes.cast(obj, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p)))[0]
        if not table[slot]:
            raise RuntimeError("Steam returned an empty interface method.")
        return ctypes.CFUNCTYPE(result, ctypes.c_void_p, *args)(table[slot])

    def dispatch(self, op):
        if op == "restart":
            return {"restart": bool(self.restart(self.app_id))}
        if op == "init":
            return self.initialize()
        if not self.initialized:
            raise RuntimeError("The Mac Steam session has not initialized.")
        if op in ("client", "client020"):
            self.client = self.create_interface(b"SteamClient020")
            return {"available": bool(self.client)}
        if op in ("hook-on", "hook-off") and self.client:
            enabled = (op == "hook-on")
            self.method(self.client, 22, None, WarningHook)(self.client, self.hook if enabled else WarningHook())
            self.hook_active = enabled
            return {"registered": enabled}
        if op == "user-handle":
            return {"handle": self.get_user()}
        if op in ("user", "user023"):
            h = self.get_user()
            self.user = self.find_user(h, b"SteamUser023") if h else None
            return {"available": bool(self.user), "handle": h}
        if op in ("input", "input006"):
            h = self.get_user()
            self.input = self.find_user(h, b"SteamInput006") if h else None
            return {"available": bool(self.input), "handle": h}
        if op in ("input-init-auto", "input-init-manual") and self.input:
            init_fn = self.method(self.input, 0, ctypes.c_bool, ctypes.c_bool)
            ok = bool(init_fn(self.input, op == "input-init-manual"))
            self.input_started |= ok
            return {"initialized": ok}
        if op == "steam-id" and self.user:
            user = self.current_user()
            if not user:
                raise RuntimeError("Steam user unavailable.")
            val = self.get_steam_id(user)
            owned = bool(
                val and self.apps
                and self.subscribed_app(self.apps, self.app_id)
                and self.app_owner(self.apps) == val
                and not self.free_weekend(self.apps)
            )
            return {"app_id": self.app_id, "low": val & 0xffffffff, "high": val >> 32, "owned": owned}
        if op in ("apps", "apps008"):
            h = self.get_user()
            self.apps = self.find_user(h, b"STEAMAPPS_INTERFACE_VERSION008") if h else None
            return {"available": bool(self.apps), "handle": h}
        if op == "launch-command" and self.apps:
            buf = ctypes.create_string_buffer(1024)
            fn = self.method(self.apps, 26, ctypes.c_int, ctypes.c_void_p, ctypes.c_int)
            cnt = fn(self.apps, buf, len(buf))
            if not 0 <= cnt <= len(buf) or b"\0" not in buf.raw:
                raise RuntimeError("Steam returned an invalid launch command line.")
            return {"count": cnt, "data": base64.b64encode(buf.value).decode("ascii")}
        if op == "logged-on" and self.user:
            return {"logged_on": bool(self.method(self.user, 1, ctypes.c_bool)(self.user))}
        raise RuntimeError(f"Steam interface unavailable for {op}")

    def close(self):
        if self.initialized:
            if self.hook_active:
                self.dispatch("hook-off")
            if self.input_started:
                self.method(self.input, 1, ctypes.c_bool)(self.input)
                self.input_started = False
            self.shutdown()
            self.warnings.clear()
            self.user = self.client = self.apps = self.input = None
            self.initialized = False


def provision(steam, out_dir):
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    steam.dispatch("init")
    steam.dispatch("user")
    steam.dispatch("apps")
    doc = steam.dispatch("steam-id")
    if not doc.get("high"):
        raise RuntimeError("Steam did not return a signed-in account. Sign in to Steam on this Mac and retry.")
    if not doc.get("owned"):
        raise RuntimeError(f"Steam reports this account does not own app {steam.app_id}.")
    profile = {"app_id": steam.app_id, "owned": True, "low": doc["low"], "high": doc["high"]}
    out_path = out_dir / "SteamProfile.plist"
    out_path.write_bytes(plistlib.dumps(profile, fmt=plistlib.FMT_BINARY))
    steam_id = (doc["high"] << 32) | doc["low"]
    print(f"Verified ownership of app {steam.app_id} for Steam account {steam_id}. Wrote {out_path}.", flush=True)
    return out_path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--app-id", type=int, required=True, help="Steam AppID of the game")
    p.add_argument("--out-dir", type=Path, default=Path("."), help="Directory for SteamProfile.plist / WiFiPairing.plist")
    p.add_argument("--sdk", type=Path, default=SDK, help="Path to macOS libsteam_api.dylib")
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check-steam", action="store_true", help="Verify macOS Steam client responds for --app-id")
    mode.add_argument("--provision", action="store_true", help="Verify ownership and write SteamProfile.plist")
    mode.add_argument("--prepare-wifi", action="store_true", help="Generate self-signed cert and WiFiPairing.plist")
    mode.add_argument("--wifi", action="store_true", help="Serve live Steam verification over TLS-pinned LAN Wi-Fi")
    args = p.parse_args()

    if args.prepare_wifi:
        from steam_ios_wifi import prepare_pairing
        prepare_pairing(args.out_dir)
        return

    with tempfile.TemporaryDirectory(prefix="daisy-steam-") as tmp:
        d = Path(tmp)
        prev = Path.cwd()
        (d / "steam_appid.txt").write_text(f"{args.app_id}\n")
        os.chdir(d)
        steam = None
        try:
            steam = MacSteam(args.app_id, args.sdk)
            if args.check_steam:
                print(steam.initialize())
            elif args.provision:
                provision(steam, args.out_dir)
            elif args.wifi:
                from steam_ios_wifi import serve_wifi
                serve_wifi(args.out_dir, steam, make_validator(args.app_id))
        finally:
            if steam:
                steam.close()
            os.chdir(prev)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except (AttributeError, RuntimeError, OSError, ValueError) as e:
        sys.exit(f"Steam helper stopped: {e}")
