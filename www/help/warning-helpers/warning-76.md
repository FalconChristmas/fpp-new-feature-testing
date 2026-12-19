# FPPD Started in Safe Mode
FPPD kept crashing soon after it started, so it was started again in **safe mode**: no plugin is loaded, and whatever the plugins add (their commands, outputs, pages that need them) is unavailable until FPPD is restarted normally. Everything else works as usual.

When FPPD died while loading a plugin, the warning names that plugin. That plugin is almost always the cause, often because it was built for an earlier FPP version.

1. Open the [Plugin Manager](../../plugins.php) (under Content Setup) and **update** the plugin named in the warning, or **uninstall** it.
2. **Restart FPPD** (the button at the bottom of every page). It starts normally, with plugins, and this warning goes away.
3. If it crashes again and comes back in safe mode, check `fppd.log` and the **Crash Reports** tab of the [File Manager](../../filemanager.php). When no plugin is named, the crash happened after the plugins had loaded, and the crash report shows where.

Safe mode is used by FPP's desktop app, which runs FPPD itself.
