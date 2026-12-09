# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [Unreleased]

### Added
- Priority edits are now sent to Redmine too. The sync learns the server's priority ids (all of them once, then those of the synced issues); a priority is sent through the list's priority mapping or, without one, the priority name the sync reads as that letter. "No priority" is not sent, as Redmine issues always have one.
- A list setting "Send title and priority edits to tracker" (GUI list dialog, TUI list editor item 9). It is on by default, also for existing lists (schema version 12), so nothing changes until it is switched off; status changes keep their own setting.
- Before the database is upgraded to a new schema version, a copy at the old version is saved next to it (e.g. `goforit-schema11.db` beside `goforit.db`), so the previous program version can still be used with it. The three newest copies are kept. If the copy cannot be written, the database is not upgraded.

---

## [2.0.12] - 2026-12-05

### Added
- Sorting of the task lists by tracker, issue / merge request number (HQD-9 before HQD-10), status, priority, due date, title or issue type, ascending or descending: a selector next to the due filters, `:sort <field> [desc]` / `:sort off` in the TUI. The order is shared by all tabs, the GUI and the TUI; tasks without a value stay at the end. While a list is sorted, dragging (GUI) and J / K (TUI) do not reorder it.
- Only one GUI and one TUI run per database; the two still run side by side. Starting the GUI again shows the running window (also from the tray or minimized) instead of opening a second copy; starting a second TUI for the same database prints a warning with the pid of the running one and exits. Another database (`--db`) is not affected, and a copy that crashed does not block the next start.

### Changed
- Lists still marked with the old "Todo.txt" provider (their tasks have long been kept in the database) become ordinary local lists (schema version 11). Nothing changes for their tasks.

### Fixed
- A rare crash on exit or when reloading translations: Qt translates some network error messages on its own threads, and the translator's dictionaries could be freed or rebuilt while such a thread was reading them.

---

## [2.0.11] - 2026-12-04

### Added
- Moving a tracker task between open statuses (e.g. To-Do → Blocked or Waiting for Reply) is sent to the tracker where it can express that status: Jira through a transition to a status of that name, YouTrack and Redmine through a status mapped to it in the list settings, Nextcloud for In Progress. As before, sending statuses has to be enabled in the list settings.
- A notification when a Jira or YouTrack issue that blocks an open task ("is blocked by", "depends on") is closed, saying whether other blockers remain. It uses the task-change notification settings; links stored by 2.0.10 are compared from the second sync on.
- What has not reached a tracker yet (status, description and comment changes, unconfirmed worklogs) is counted in the header (⇡ N) and in the TUI tab row, and listed in a dialog and with `:pending` in the TUI. A change can be dropped there, and "Send now" syncs the lists concerned; worklogs older than 14 days, which are no longer retried, are marked.

- Related tasks for Redmine (parent and relations; the sync asks for `include=relations` unless the list query has its own `include=`), GitLab merge requests and GitHub pull requests (the issues they close with "Closes #12", "fixes group/proj#3" and similar). The other side of a link is shown too: an issue lists the merge request that closes it, a parent its sub-tasks, a blocked task what blocks it.
- "Reset to defaults" in a list's status mapping: the tracker's statuses are loaded again without the custom mapping, or, when they cannot be loaded, the listed statuses are mapped by name.
- The tracker's issue type (Jira and YouTrack type, Redmine tracker, GitHub issue / pull request, GitLab issue type / merge request) is shown next to a task in the list and in the TUI preview, and can be filtered: a type selector next to the due filters, or `type:bug` in the search.
- Editing a tracker task's title or priority is sent to the tracker. The title goes to Jira, YouTrack, GitHub, GitLab, Redmine, Todoist and Nextcloud (only when the tracker title changes, not for a tag or due-date edit); the priority goes where the list's priority mapping names a remote priority for it (Jira, YouTrack, Todoist and Nextcloud; not GitHub / GitLab labels or Redmine). Like other changes they wait in the queue until the tracker confirms them, and a queued priority is kept by syncs.

### Fixed
- The status mapping of a Redmine list listed the internal `_statuses_fetched` entry as a status.
- A status changed locally is no longer undone by the next sync while the tracker still reports the same status; this covers trackers that cannot express it (GitHub has no "waiting") and changes that are not sent. When the status changes on the tracker, the tracker's status applies.

### Changed
- The database is upgraded to schema version 10 on the first start (two columns that remember the tracker status seen by the last sync, and the issue type).

---

## [2.0.10] - 2026-12-03

### Added
- Two new tabs between the timer and Done: **Waiting** (tasks in review and the new status "Waiting for Reply") and **On Hold** (the new status "Blocked" and "Paused"). Such tasks leave the To-Do list; each tab has its own status filter, the timer can still run on them, and the tab labels show how many tasks they hold. Tracker statuses such as "Waiting for Info", "Feedback" or "Pending" map to Waiting for Reply, "Blocked" or "On Hold" to Blocked. When the six tab names do not fit the window, the tab bar shows icons.
- Related tasks from Jira (issue links such as "blocks" / "is blocked by", the parent and the sub-tasks) and YouTrack: a "Related" tab in the task details with links to the tracker, marking issues that are tasks of the same list; the TUI preview shows them above the description.
- Merge requests in the related tasks: GitLab MR and GitHub PR links in a task's description or comments, and MR / PR tasks whose title or description names the task's key, are listed with the list they are in and their state there; an MR task lists the tasks it names. Related issues that are tasks of any list show that list.
- TUI: tabs 4 Waiting and 5 On Hold (Done and Canceled move to 6 and 7, tab 1 shows the active tasks); the status picker sets Waiting for Reply with 7 or w and Blocked with 8 or b; on an 80-column terminal the tab row uses short names.

### Changed
- The database is upgraded to schema version 8 on the first start: a column for related tasks, and the columns named after Jira from when it was the only tracker get neutral names (`jira_key` → `remote_key`, `jira_synced_seconds` → `worklog_synced_seconds`, `jira_url` → `server_url`, `jira_user` → `server_user`, `jira_jql` → `remote_query`). Earlier versions of the app cannot use the upgraded database; scripts that read it need the new column names.
- "On Hold" tracker statuses now map to Blocked instead of Paused, and "Waiting for review" to In Review. Lists with an explicit status mapping keep it.

---

## [2.0.9] - 2026-12-03

### Added
- Task status "In Review" for work waiting for review or testing: such tasks stay in the To-Do list with their own badge and filter tab instead of going to Done. Tracker statuses with "review", "testing" or "QA" in the name map to it by default; lists with an explicit mapping (e.g. "Under review" → Done) keep it until changed in the list settings. In the TUI the status picker sets it with 6 or r.

### Fixed
- With the GUI and the TUI open at once, each shows the other's changes within a couple of seconds, and saving a task no longer undoes a change made in the other one (KB-165).
- Status changes, descriptions and comments for a tracker are kept until the tracker accepts them and sent again after the next successful sync, also after a restart; a status change waiting to be sent is no longer undone by syncing (KB-164).
- Worklogs that could not be posted (offline, server error) are posted again after the next successful sync of their list, also after a restart; with the GUI and the TUI open at once they are posted only once (KB-163).
- Two Todoist sync error messages are translated (KB-160).
- After importing a backup while the wallet password prompt is open, the status no longer asks to enter the tokens again for every tracker list; it waits until the wallet is unlocked (KB-166).
- The "Today", "Overdue" and "This Week" filters move on at midnight (KB-167).
- Todoist no longer asks about the old ids of deleted tasks on every sync (KB-168).
- The token of a list removed while the wallet was locked is deleted from the wallet even if the database was moved since (KB-169).
- Closing the terminal running the TUI, logging out or `kill` no longer loses a running timer session: it is logged (and its worklog posted) like on a normal quit, and the terminal is restored (KB-162).
- Nextcloud: task titles no longer show `&amp;` or `&#13;`, and closing, describing or commenting a task reaches the server again; existing tasks keep their timers (KB-161).

### Changed
- The database is upgraded to schema version 6 on the first start (a new table for tracker changes waiting to be sent).
- Tracker tokens are read from the keyring in one request at start instead of several requests per tracker list (KB-159).

---

## [2.0.8] - 2026-12-01

### Changed
- User data (database, fallback credentials file, user translations) lives in `~/.local/share/go-for-it-qt` instead of `~/.local/share/go-for-it-qt/go-for-it-qt`. The old directory is moved there on the first start; tracker tokens follow the database.

### Fixed
- Tracker tokens are kept when the database file is renamed or moved outside the app (KB-158).

---

## [2.0.7] - 2026-12-01

### Fixed
- Next/previous task (Alt+Down/Up, tray, mini player) stays within the filtered list (KB-143).
- The mini player's pin button hint says what it does instead of naming Ctrl+M (KB-144).
- Due-date reminders repeat once a day: a task due today is reminded again when it becomes overdue, and a postponed task on its new date (KB-145).
- Descriptions and comments removed on a tracker are removed locally on the next sync (KB-146).
- The ambient sound and its volume are remembered between runs, and their names follow a language change (KB-147).
- KDE Plasma (Wayland): the main window reopens where it was last moved to (KB-148).
- KDE Plasma (Wayland): keeping the mini player on top and restoring window positions no longer stop working after the mini player was shown and hidden a few times (KB-149).
- The mini player's pin button is hidden on Wayland desktops other than KDE Plasma, where it had no effect (KB-150).
- Todoist works again: it uses Todoist API v1 now that REST v2 is shut down. Existing tasks are moved to the new Todoist ids automatically, and the list's server URL is honoured (KB-151).
- Double-clicking a task to read its details no longer stops a timer running on another task (KB-152).
- After importing a backup, the app names the tracker lists whose API token has to be entered again (KB-153).
- A keyring (KWallet, GNOME Keyring) that is started on demand is used instead of the fallback file (KB-154).
- The window opens at once while the wallet password dialog is shown; tracker lists sync with their tokens once it is answered (KB-155).
- A token saved while the wallet is closed goes to the keyring once it is opened, not to the fallback file (KB-156).
- Saving list settings no longer rewrites an unchanged token in the keyring (KB-157).

---

## [2.0.6] - 2026-11-26

### Added
- Lists can be switched from the toolbar: the button with the current list's name opens a menu with the views, all lists and "Manage lists…"; a list's checkbox adds it to (or removes it from) the lists shown together.
- TUI: the list picker (`L`) checks the lists already shown, so `Space` adds lists to the current view or removes them and `Enter` applies it; without changes `Enter` still opens the highlighted list.

### Changed
- The "Switch View / Filter" submenu moved out of the ☰ menu into the toolbar list switcher.

---

## [2.0.5] - 2026-11-16

### Fixed
- Desktop: ensure mini player stays on top on KDE Plasma (Wayland) by matching window identity via fallback resource class when process PID is zero, matching window title without compositor suffixes, and ensuring script file is flushed before KWin execution (KB-124).
- Desktop: the mini player "Always on Top" no longer pins the main window or task dialogs whose title contains "Mini" (KB-131).
- Sync: Jira, GitLab and YouTrack lists again mark issues done locally when they are closed on the tracker; GitLab results without a total count are no longer trusted across pages (KB-128..130).
- Database: schema upgrades now run step by step from whatever version a database is at (KB-132).
- Lists: if removing a list fails, its API token is kept (KB-133).
- Database: opening a database created by a newer version no longer modifies it (KB-135); replacing an existing backup file is atomic (KB-138).
- Lists: if saving a list fails, its stored API token is left unchanged (KB-136).
- Sync: a sync that failed part-way now says the list may be incomplete instead of reporting success (KB-137).
- Desktop: unpinning the mini player right after it appears no longer gets undone by pending pin retries (KB-140).
- Packaging: the Arch `.SRCINFO` files point at the release tag, as `PKGBUILD` does, instead of the `main` branch (KB-141).
- Desktop: the mini player reopens where it was last moved to, also on KDE Plasma Wayland via a KWin script (KB-142).

---

## [2.0.4] - 2026-11-15

**Upgrade note:** issue tracker API tokens move from the SQLite database to the system keyring on first start
(see Security below). Downgrading to 2.0.3 afterwards leaves the lists without tokens; re-enter them there.

### Security
- Remote credentials: moved issue tracker tokens (Jira, GitHub, GitLab, Redmine, Todoist, CalDAV) out of SQLite database into Freedesktop Secret Service (`org.freedesktop.secrets`) with a dedicated `0600`-permission fallback file (`credentials.json`), automatically migrating existing database tokens and ensuring database backups contain no plaintext secrets (KB-105).
- Remote credentials: hardened keyring token isolation in test mode, completed prompt-based wallet unlock flow with database-wide batch unlocking, scoped tokens by database path, enforced atomic 0600 file permissions via umask 0077, and prioritized newer fallback file tokens over stale keyring entries (KB-106..114).

### Fixed
- TUI: activity heatmap on dashboard view now dynamically reflects the exact date range and wraps into week-aligned rows, preventing truncation of recent days on standard 80-column terminals (KB-115).
- Billing reports: project names containing angle brackets or special characters are now HTML-escaped, preventing them from being stripped in generated PDF documents (KB-116).
- Task comments: TaskDetailsDialog and TUI now verify database write results when posting comments, preventing unpersisted comments from falsely displaying as saved (KB-117).
- CI: install `poppler-utils` so the PDF report test can run, and make the KB-116/KB-117 regression tests actually detect their defects (KB-118..120).
- Browser links: tasks without an issue key in GitHub/GitLab lists again open the first link from their description, as before the tracker refactoring (KB-121).
- TUI: PDF export (dashboard `p`, `:export-pdf`) in `go-for-it-tui` no longer aborts the process and leaves the terminal in raw mode; it explains that PDF export needs `go-for-it-qt --tui` (KB-122).
- Mini player: detached window as an independent top-level window and integrated KWin Scripting to keep the mini player always on top and across all workspaces under Wayland without modifying foreign application windows (KB-96, KB-97).
- Mini player: resolved duplicate `Ctrl+M` shortcut conflict in `Main.qml` (KB-93).
- Keyboard navigation: pressing `Enter`/`Return` inside text editors or spin boxes no longer opens task details dialog, and pressing `Enter` on the To-Do list now opens the highlighted active task (KB-91, KB-92).
- Localization: added 7 missing translation strings (ambient mode help, task details hint, Jira transition and invalid number messages, heatmap weekday labels) to all supported languages (uk, de, fr, es, it) (KB-94).
- Localization: added missing translation for CalDAV VTODO response error and preserved actual server status codes (KB-104).
- Mini player: executed KWin Scripting calls asynchronously without blocking the UI thread (KB-100), ensuring the temporary script file stays readable until evaluation completes with unique plugin identifiers (KB-102).
- TUI: corrected project and context line rendering on dashboard view that previously printed raw format placeholders (KB-103).
- Nextcloud: a failed status push (network or HTTP error while reading the task, or a response without a VTODO) is now reported in the status bar instead of failing silently (KB-98).
- Dashboard: the activity heatmap now always starts on a Monday and ends today, instead of showing future days or leaving out the most recent days (KB-99).
- Tests: anchored analytics dashboard test timestamps to prevent rollover failures after local midnight (KB-95).
- Tests: network tests that lift test mode now restore it with an RAII guard, also when an assertion fails (KB-101).

---

## [2.0.3] - 2026-11-13

### Added
- Main window: double-clicking a task or pressing `Enter`/`Return` now opens the task details dialog (Markdown description and comments) both in the task list view and on the active task in the timer view.
- Mini player: added an `Always on Top` (`📌`) toggle button, an ambient sound ("melody") switcher (`🎧`), and a checkable action in the system tray menu to show/hide the mini player.
- Ambient focus sounds: added `Ocean Waves (Surf)` (`Шум океану (Хвилі)`) ambient sound mode in GUI, Mini Player, and TUI (`:ambient ocean`).

### Fixed
- Ambient sound selector in the timer view no longer renders blank dropdown items (`availableModes()` now exposes both `name` and `label`, and `TimerView` binds `textRole: "name"`).
- Mini player no longer sets `Qt.Tool` (which caused window managers to hide it when switching windows), and its Play/Pause button uses fixed geometry so it no longer jumps when toggling the timer.

---

## [2.0.2] - 2026-11-12

### Added
- Mini player: previous/next task buttons to switch the active task without restoring the main window.
- German, Spanish, French and Italian translations of the desktop entry.

### Fixed
- GitLab sync no longer fails with HTTP 400: requests used `order_by=id`, which GitLab rejects; they now use `order_by=created_at`, and sync errors show the reason returned by GitLab (KB-90).
- Mini player no longer closes when the main window is hidden to the tray, and it can be dragged (uses the window system move, so it also works on Wayland).
- Status push: Jira reopen targets "To Do", Jira falls back to Bearer auth and reports a missing transition, Nextcloud sets/clears `COMPLETED` and `PERCENT-COMPLETE`, YouTrack picks the mapped todo/done state and braces multi-word names, and invalid TUI duration input is rejected instead of setting the maximum.

---

## [2.0.1] - 2026-11-10

### ✨ Added
- Remote issue completion and reopening status synchronization for Jira (via transitions API), YouTrack (via commands API), and Nextcloud CalDAV (via VTODO STATUS), in addition to GitHub, GitLab, Redmine and Todoist (KB-86).

### 🛡️ Comprehensive Stability, Synchronization & Quality Fixes (KB-1 – KB-87)
This maintenance release resolves the review findings KB-1 – KB-87 identified during systematic auditing (KB-11 was a product question, not a defect), accompanied by regression tests:

- **Issue Tracker Synchronization**:
  - Extended remote list recognition in `AppController::isCurrentListRemote()` to cover Redmine, Todoist, and Nextcloud (KB-87).
  - Preserved repository qualifier prefixing and default `is:open` constraints on GitHub search queries with non-state filters like `is:issue` (KB-77, KB-84).
  - Handled pagination shifts and safe closed-issue reconciliation across Jira, GitHub, GitLab, Redmine, YouTrack and Nextcloud (KB-3, KB-5, KB-12 – KB-22).
  - Preserved custom closed status names for Redmine mappings (KB-82).
  - Confined Nextcloud ICS updates strictly to VTODO property blocks, preserving alarms and multi-line descriptions (KB-63, KB-64, KB-65).
  - Preserved unclosed code fences and prevented empty text nodes in Markdown-to-ADF Jira parser (KB-61, KB-62).
  - Added Bearer token fallback for Jira worklog and priority queries upon 401 response, without pinning a list to Bearer after its credentials are fixed (KB-44, KB-48, KB-52).

- **Terminal UI (TUI)**:
  - Clamped minute input in settings to prevent integer arithmetic overflow when converting to seconds (KB-85).
  - Handled ANSI escape sequences correctly in visible display width calculation and line truncation (KB-76).
  - Truncated Markdown headings, tables, list titles, and preview pane rows to terminal column width (KB-70, KB-73, KB-80).
  - Fixed list picker to open highlighted row on Enter without stale preselection (KB-79).
  - Flushed and logged running timer sessions upon TUI exit (`q`, `:q`, `:wq`) (KB-78).
  - Masked API token input in list editor (KB-68).
  - Supported multibyte UTF-8 and non-BMP Unicode characters in input buffers (KB-39).

- **Core & Timer Reliability**:
  - Normalized minimum integer durations (`INT_MIN`) in schedule calculations to avoid signed overflow and Debug assertions (KB-83).
  - Bound TaskDetailsDialog modifications strictly to task ID instead of shifting proxy rows (KB-71).
  - Updated GUI shortcut bindings dynamically via notifying `shortcutMap` property (KB-72).
  - Aligned productivity heatmap start date to Monday with exact day counts and localized weekday labels (KB-81).
  - Populated documented environment variables (`GOFI_REMAINING_SEC`, `GOFI_DURATION_SEC`) in system hooks (KB-69).
  - Preserved Pomodoro cycle and active task state when re-selecting the current list (KB-59, KB-67).
  - Enforced strict owner-only file permissions (`0600`) on billing exports and activity logs (KB-30, KB-34).

See [FIXES.md](FIXES.md) for the full catalog and test slot references.

---

## [2.0.0] - 2026-11-07

### 🚀 Major Architecture Rewrite (C++20 & Qt 6)
- Complete rewrite from original Vala/GTK3 code to modern **C++20** and **Qt 6** (`Qt Quick Controls 2` / `QML` and standalone terminal client).
- **Single-File SQLite Engine (`goforit.db`)**:
  - Replaced text-file synchronization issues with a transactional SQLite database engine.
  - Full support for live migrations, runtime database relocation (`--db <path>`), and instant backup import/export.
- High-performance, low-latency architecture with zero third-party framework dependencies outside Qt 6.

### 🌐 7 Native Issue Tracker & Task Integrations
- **GitHub**: Synchronize repository Issues and Pull Requests; filter by repo/label; download discussion threads and PR metadata; auto-log time.
- **GitLab**: Synchronize group and project Issues and Merge Requests; fetch full discussions; native spent time logging (`/spend` API).
- **Jira (Cloud & Data Center)**: Synchronize issues via custom JQL filters; parse Jira v3 ADF rich text and descriptions; automatic Pomodoro worklog logging.
- **JetBrains YouTrack**: Sync issues via custom YouTrack search queries; markdown rendering; automatic WorkItem time tracking.
- **Redmine**: REST API sync with custom project/query filters; spent time logging via Redmine Time Entries API.
- **Todoist**: Sync v9 REST API integration with section and label mapping; real-time task updates.
- **Nextcloud Tasks**: CalDAV (`VTODO`) and Nextcloud OCS API sync for 100% private self-hosted cloud task management.
- **Unified Multi-Account & Multi-List Views**:
  - Aggregate tasks across multiple accounts and providers in unified views.

### 🎯 Remote Status & Priority Mapping
- **Local 5-State Workflow**: To-Do, In Progress, Paused, Done, and Canceled / Rejected.
- **Per-Integration Custom Mapping**:
  - Flexible per-provider rules to map any remote status to local workflow states.
  - Remote priority mapping: assign remote priorities (e.g. Critical, Blocker, High, Low, P1..P5) to local Todo.txt priorities `(A)`, `(B)`, `(C)`, `(D)`, `(E)` or `None`.
  - Configurable via dedicated GUI settings tabs and persisted in SQLite.

### ⌨️ Standalone Terminal UI (`go-for-it-tui`) with Vim Keys
- Standalone ncurses-free ANSI terminal UI executable (`go-for-it-tui`) or via `go-for-it-qt --tui`.
- **Full Vim Navigation**:
  - Motion: `j` / `k` / `gg` / `G` / `Ctrl+d` / `Ctrl+u`, item reordering (`Shift+j` / `Shift+k`).
  - Modes: Normal, Insert (`o`, `a`), Inline Edit (`i`, `e`, `cw`), Multi-line description editor (`Shift+e`).
  - Priority cycling (`P`) and Ex-commands (`:p <A-E>`, `:priority <A-E>`).
  - Quick browser jump (`w` or `gx`) to open Jira/GitHub/GitLab/YouTrack/Redmine/Todoist issue URL in default browser.
  - Live preview pane (`p`), live search (`/`), list picker (`L`), status switcher (`1`..`6` or `gt`/`gT`).
- **ANSI Color Coding**:
  - Vivid visual distinction for priorities: `(A)` Bold Red, `(B)` Bold Yellow, `(C)` Cyan, `(D)` Green, `(E)` Magenta.
  - Rendered across task lists, preview pane, and standalone markdown viewer (`--md <file>`).

### 📊 Productivity Dashboard & Billing Reports
- Interactive visual statistics for completed Pomodoro intervals:
  - Daily, weekly, and monthly productivity breakdowns.
  - Time allocation distribution by project (`+Project`) and context (`@Context`).
- **GitHub-style Heatmap**: Visual activity grid displaying intensity of completed focus sessions over time.
- **Billing & Freelance Export**:
  - Export professional PDF and CSV reports detailing hours spent per task and project for clients or management.

### 🪟 "Always-on-Top" Mini-Player (Picture-in-Picture Widget)
- Compact, floating, semi-transparent window pinned above all workspaces (`Ctrl+M` toggle).
- Displays the active task title, countdown ring, and one-click Pause/Done controls.
- Optimized for distraction-free coding inside full-screen IDEs or multi-monitor setups.

### 📅 Due Dates & Smart Lists
- Full standard support for Todo.txt `due:YYYY-MM-DD` tags.
- Built-in smart lists: **Today**, **Overdue**, and **This Week**.
- Proactive desktop notifications alerting when deadlines approach.

### 🎧 Ambient Focus Sound Generator
- Procedural real-time sound synthesizer powered by `Qt6::Multimedia` / `QAudioSink`.
- Background soundscapes to enhance concentration: **White Noise**, **Gentle Rain**, and **Mechanical Clock Ticking**.
- Automatic smart pause during Pomodoro break intervals and resume during work cycles.

### 🪝 Focus Mode System Hooks & DND Integration
- **Desktop Do Not Disturb (DND)**:
  - Automatic notification inhibition across GNOME Shell, KDE Plasma, and Freedesktop desktops during Work sessions.
  - **Screen Sleep Inhibit**: Prevents idle sleep and screen locking during active Pomodoro intervals.
- **Custom User Hooks**:
  - Run arbitrary shell commands or scripts on lifecycle events (`on_work_start`, `on_break_start`, `on_pomodoro_completed`, `on_task_completed`).
  - Standard hooks directory: `~/.config/go-for-it/hooks/` with automated sample script creation.
  - Exposes context via `$GOFI_EVENT`, `$GOFI_TASK_TITLE`, `$GOFI_TASK_KEY`, `$GOFI_TASK_ID`, `$GOFI_PHASE`, `$GOFI_DURATION_SEC`.
  - TUI Ex-commands `:dnd [on|off]`, `:hooks [on|off]`, and `:hook test <event>`.

### 📦 Packaging & CI/CD
- GitHub Actions CI workflow generating Ubuntu/Debian `.deb` packages automatically on tagged releases (`v*`).
- Ready-to-build Arch Linux `PKGBUILD` and Debian packaging files.

---

## [1.9.5] - 2026-11-06

### Added
- Initial C++20 / Qt 6 port of Go-For-It with SQLite storage engine.
- Jira and JetBrains YouTrack initial synchronization.
- Basic Pomodoro timer and Qt Quick Controls 2 user interface.
