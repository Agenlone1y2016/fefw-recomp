# SPDX-License-Identifier: GPL-3.0-or-later
"""The Decky plugin's backend: the panel's calls, handed to py_modules/fefw_launcher.py."""

import asyncio
import os

import decky

import fefw_launcher


PAUSE_FLAG_PATH = "/tmp/fefw-recomp-pause"


def _set_pause_flag(paused: bool):
    try:
        if paused:
            with open(PAUSE_FLAG_PATH, "w", encoding="utf-8") as f:
                f.write("1\n")
            os.chmod(PAUSE_FLAG_PATH, 0o644)
        elif os.path.exists(PAUSE_FLAG_PATH):
            os.unlink(PAUSE_FLAG_PATH)
    except OSError as e:
        decky.logger.warning("pause flag update failed: %s", e)


class Plugin:
    async def _main(self):
        _set_pause_flag(False)
        async def done(result):
            decky.logger.info("job ended: %s", result)
            await decky.emit("fefw_job_done", result)

        self.controller = fefw_launcher.Controller(
            os.path.join(decky.DECKY_PLUGIN_SETTINGS_DIR, "settings.json"), decky.DECKY_USER_HOME, on_done=done,
            plugin_version=decky.DECKY_PLUGIN_VERSION, data_dir=decky.DECKY_PLUGIN_RUNTIME_DIR)

    async def _unload(self):
        _set_pause_flag(False)
        await self.controller.close()

    def _answer(self, action=None):
        """The state after `action`; what it refused is in "error"."""
        if action:
            try:
                action()
            except fefw_launcher.LauncherError as e:
                self.controller.error = str(e)
        return self.controller.state()

    async def get_state(self):
        return self._answer()

    async def watch(self):
        return self.controller.watch()

    async def set_install(self, folder: str):
        return self._answer(lambda: self.controller.set_install(folder))

    async def refresh(self):
        await self.controller.refresh()
        return self._answer()

    async def reread(self):
        await self.controller.reread()
        return self._answer()

    async def start(self, kind: str):
        return self._answer(lambda: self.controller.start(kind))

    async def set_keep_awake(self, on: bool):
        return self._answer(lambda: self.controller.set_keep_awake(on))

    async def hold_sleep(self, battery: int, ac: int):
        # not _answer: the panel must know when this could not be recorded, and then leaves the timers alone
        self.controller.hold_sleep(battery, ac)

    async def release_sleep(self):
        self.controller.release_sleep()

    async def note(self, text: str):
        decky.logger.info("panel: %s", text)

    async def set_setting(self, setting: str, choice: str):
        try:
            await self.controller.set_setting(setting, choice)
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return self._answer()

    async def set_send_reports(self, enabled: bool):
        try:
            await self.controller.set_send_reports(bool(enabled))
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return self._answer()

    async def set_prerelease(self, enabled: bool):
        try:
            await self.controller.set_prerelease(bool(enabled))
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return self._answer()

    async def report_run(self, started_at: int = 0):
        result = await self.controller.report_run(started_at)
        if result.get("sent"):
            decky.logger.info("anonymous issue report uploaded (trigger=%s)", result.get("trigger"))
        elif result.get("error"):
            decky.logger.warning("anonymous issue report failed: %s", result.get("error"))
        return result

    async def list_mods(self):
        await self.controller.list_mods()
        return self._answer()

    async def toggle_mod(self, folder: str, enable: bool):
        renames = {}
        try:
            renames = await self.controller.toggle_mod(folder, enable)
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return dict(self._answer(), mod_renames=renames)

    async def reorder_mods(self, folders: list):
        renames = {}
        try:
            renames = await self.controller.reorder_mods(folders)
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return dict(self._answer(), mod_renames=renames)

    async def delete_mod(self, folder: str):
        try:
            await self.controller.delete_mod(folder)
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return self._answer()

    async def set_dll_mods(self, enabled: bool):
        try:
            await self.controller.set_dll_mods(enabled)
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return self._answer()

    async def inspect_mod_source(self, path: str):
        try:
            preview = await self.controller.inspect_mod_source(path)
            return {"preview": preview, "error": None}
        except fefw_launcher.LauncherError as e:
            return {"preview": None, "error": str(e)}

    async def install_staged_mods(self, session_id: str, selections: list):
        try:
            await self.controller.install_staged_mods(session_id, selections)
        except fefw_launcher.LauncherError as e:
            self.controller.error = str(e)
        return self._answer()

    async def cancel_mod_install(self, session_id: str):
        await self.controller.cancel_mod_install(session_id)

    async def browse_mods(self, source: str = "all", sort: str = "popular", query: str = "", page: int = 1):
        try:
            data = await self.controller.browse_mods(source, sort, query, page)
            return {"page": data, "error": None}
        except fefw_launcher.LauncherError as e:
            return {"page": None, "error": str(e)}

    async def mod_detail(self, source: str, mod_id: str):
        try:
            data = await self.controller.mod_detail(source, mod_id)
            return {"detail": data, "error": None}
        except fefw_launcher.LauncherError as e:
            return {"detail": None, "error": str(e)}

    async def download_mod(self, item: dict, file: dict, download_id: str = ""):
        def on_progress(prog):
            asyncio.ensure_future(decky.emit("fefw_mod_download_progress", prog))

        try:
            preview = await self.controller.download_mod(item, file, on_progress=on_progress, download_id=download_id)
            return {"preview": preview, "error": None}
        except fefw_launcher.LauncherError as e:
            return {"preview": None, "error": str(e)}

    async def download(self, kind: str, setting: str, choice: str):
        return self._answer(lambda: self.controller.download(kind, setting, choice))

    async def cancel(self):
        return self._answer(self.controller.cancel)

    async def set_game_paused(self, paused: bool):
        _set_pause_flag(bool(paused))
