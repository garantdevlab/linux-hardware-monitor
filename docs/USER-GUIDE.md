# User guide

## Sensor tables

Browse readings grouped by device and measurement type. Arrange the sensor tree across one to five side-by-side panels. Each table has up to five columns for the sensor name, current value, session minimum, maximum, and average. Column widths can be adjusted independently in each panel.

### Compact sensor table

On the tested system, the table uses the system font at 9 pt by default, with 18 logical pixel rows and 23 logical pixel headers. Heights are derived from font metrics and grow with the font size. Qt handles scaling to physical pixels. OpenType `tnum` is enabled when the font supports tabular figures.

Numbers are right-aligned and names are left-aligned. All five columns can be resized independently in each panel. The name column initially adapts to the window width. After manual resizing, widths are saved and changes in readings do not widen the columns. Truncated text displays an ellipsis, and the full text is available in a tooltip.

Reading states have distinct text styles. Fresh readings use regular text. Stale readings use `[~]` and italics. Unavailable readings show `—`. Errors show `! Error` in bold. A measured `0 RPM` remains zero. Selection uses the Qt palette. Hover updates only the previously and currently hovered rows and resets on scrolling or expansion.

### Window layout

Use the toolbar buttons numbered 1 through 5 to change the number of visible panels. Dividers are draggable, and visible panels stay open. The panels share the width equally the first time a layout is selected. When returning to a layout, the app restores the previous panel sizes and scales them to the available space. Clicking the active layout button leaves its sizes as set.

Hidden panels retain their headers and column widths. If a panel is too narrow, its table scrolls horizontally so the remaining columns are accessible. The window can stay narrower than the combined width of all columns.

Panels are filled from left to right in source order. Continuation headers repeat the group hierarchy, and each sensor occupies one row. Clicking any instance of a group header controls that group's expansion in every panel. If the list exceeds the window height, the last panel scrolls through the remaining rows.

## Application settings

Choose the interface language on the first settings tab. English is the default. Available languages are English, Русский, Deutsch, Français, Español, 简体中文, and العربية. Confirm the selection to apply it while the window is open and keep it across restarts. Arabic enables a right-to-left layout, and the other languages use left-to-right layout. Number formatting follows the system locale independently of the interface language. JSON formatting and CLI arguments remain language-independent.

The toolbar gear opens the **General**, **Monitoring**, and **Interface** tabs. **Apply** saves all pending changes and leaves the dialog open. **OK** also closes the dialog. **Cancel** discards edits made since the last confirmation. The defaults button loads factory settings into the draft for the entire application, including the default set of up to ten built-in monitoring tiles and their visualizations. Confirming that reset with **Apply** or **OK** also resets tile sizes, colors, scales, charts, thresholds, table and window layout, statistics, and history. Saved user verifications and previously exported files are preserved. Before confirmation, **Cancel** dismisses the reset. If initial discovery is still running, default tiles are selected once discovery finishes.

Panel count, density, font size, alternating rows, highlighting, and icons update immediately. The main polling interval defaults to 2000 ms. Changing it takes effect after **Apply** or **OK** for libsensors, NVML, system telemetry, disk and network activity, and SMU in normal operation. RAPL, VID, and SMART keep their own intervals. Tile values and new history entries follow the underlying source. Smooth animations and the chart's moving time axis run independently of sensor polling. The ATA SMART temperature poll runs every 10 seconds. The statistics reset button on the **Monitoring** tab clears the minimum, maximum, and average immediately while preserving current readings and pending settings. Confirmed settings and the selected panel count are saved through QSettings in `$XDG_CONFIG_HOME/GarantDevLab/LinuxHardwareMonitor.ini`. `$XDG_CONFIG_HOME` defaults to `~/.config`.

Closing the application saves the window size, maximized state, proportions for layouts with two to five panels, manually adjusted columns, and collapsed groups identified by stable keys. On Wayland, the compositor controls window placement. To start minimized, use the settings option or pass `--start-minimized` to the executable.

The startup toggle manages `io.garantdevlab.LinuxHardwareMonitor.desktop` in the user's `$XDG_CONFIG_HOME/autostart` directory. The entry launches the current executable. If you move the build, confirm the startup setting again to update the path.

## Monitoring dashboard

Right-click a sensor and choose **Track** to add it to **Monitoring**. You can track up to **36 readings** as resizable tiles. Display them as numbers, line charts, bars, speedometer-style gauges, circular indicators, or heat maps where supported. Keep the dashboard visible on a second monitor to follow temperatures, clock speeds, and other readings while you work or play.

The dashboard keeps up to 10 minutes of reading history. Live charts show 10 minutes by default and can be set to a window of 1 to 10 minutes.

### Default monitoring tiles for new profiles

A new profile gets up to ten standard tiles once, after initial discovery and the first source readings. The default selection covers CPU temperature and utilization, a core-clock overview heat map, RAM, system drive temperature and I/O, temperature for an already active GPU, and receive and transmit rates for the primary network interface. If those readings are unavailable, the application may substitute available RAM, system drive utilization, or utilization for an already active GPU. The resulting layout may contain fewer than ten tiles. Fresh zero readings are valid. When the physical root drive or primary network interface cannot be identified unambiguously, the corresponding readings are skipped. The selection process uses no additional sources, Polkit prompts, or GPU wake-ups.

The selected readings and visualizations are saved with a flag marking setup complete. Existing profiles are left as configured, including intentionally empty profiles. Clearing the layout or changing the interface language does not restore the initial tiles. An open settings dialog defers automatic selection. Applying its current list, even an empty one, confirms the user's layout. Canceling lets initial selection finish. The chosen startup page remains as configured.

## Appearance and languages

Choose a theme and adjust font size, table density, row striping, highlighting, and icons. Set tile sizes, colors, display ranges, and layouts to suit your screen.

The interface is available in **English, Russian, German, French, Spanish, Simplified Chinese, and Arabic**. Arabic uses a right-to-left layout.

## Diagnostics and sensor limits

Inspect available sensor sources and investigate missing readings. Save a diagnostic snapshot, record a diagnostic session, or run the built-in CPU self-test.

Set your own warning thresholds for individual readings. Tile display ranges can be configured independently of warning thresholds.

See [diagnostic recording and CPU self-test](diagnostics/diagnostic-session/README.md) and [opening external archives](../packaging/universal/REPLAY.md). Review reports and attachments for sensitive details before sharing them.
