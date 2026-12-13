# Command Palette

The desktop Command Palette provides a fast local launcher for the complete capability registry. Search uses capability names, descriptions, registry keywords, task phrases, and a small local synonym map. Search does not call an AI service or read files.

## Find and launch tools

Type a tool name or a task such as “scan this code”, “why will this not upload”, “extract this table”, or “compare API versions”. Matching tools are ranked by matching query terms and name matches. The **Show** selector can narrow results to all tools, recently opened tools, favorites, or suggestions for the current input context.

Use the Up and Down keys to move between the search field and the result list. Press Enter to open the selected tool and Escape to close the palette. Clicking **Open tool** has the same effect. Selecting a result displays its description and implementation state. A selected result can be added to or removed from Favorites.

Recently opened tool identifiers, favorite tool identifiers, and the selected shortcut are stored in the user's local FLTK preferences. The recent list is capped at twelve tools. No query, pasted text, dropped path, or file contents are stored in these preferences.

## Shortcuts

The palette starts with **Ctrl+K**. Choose one of the available shortcuts in the palette to save a different setting: Ctrl+Shift+P, Ctrl+Shift+K, Ctrl+Alt+K, or Ctrl+Space. The host application should initialize its launcher button from `CommandPaletteWorkspace::shortcut_key()` and pass a `ShortcutChanged` callback so an in-session preference change updates that button immediately.

## Pasted and dropped input

Paste text or local paths into the input drop area, or drop a file onto it. The palette keeps the accepted input in memory for the current window session, classifies it as PDF, image, folder, or text, and shows the matching suggestions listed in `FULL_PLAN.md` §9.2. File classification uses the file name/extension and, for a file reference without a recognized extension, a directory metadata check. It does not open or inspect the file contents. The suggestions are local and do not start an operation.

The desktop host routes accepted text and local path references into Quick Capture Shelf when that tool is selected. The shelf stores bounded text in session memory and stores files as path references; it does not read or change the source files. Other suggested tools currently open without automatic input loading because their workspaces do not expose typed context-input APIs. In every case the palette keeps the input transient and does not start an operation or save it in preferences.

## Host integration

The desktop shell owns navigation and tool execution. It should:

1. Open the requested capability from the basic callback.
2. Pass the optional context callback and connect only the selected workspace's typed input API; the current desktop integration supports Quick Capture Shelf.
3. Initialize and update the launcher button's FLTK shortcut using the palette shortcut API and callback.

The palette itself only searches the local registry, maintains its small local preference state, and presents user-selected launch actions.
