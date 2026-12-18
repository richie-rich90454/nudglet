# FLTK 1.4.5 Shell Guidelines

Rules verified against the FLTK 1.4.5 sources and Doxygen documentation while
repairing the Nudglet desktop shell (`app/desktop/main_ui.fl`,
`app/desktop/main.cpp`). The local FLTK install under
`%TEMP%\opencode\fltk-145-install` contains only `fl_config.h` and the static
libraries, so the rules below were checked against the published 1.4.5 headers
and implementation files (`https://github.com/fltk/fltk/tree/release-1.4.5`)
and the 1.4.5 documentation at `https://www.fltk.org/doc-1.4/`.

Every pixel value in this document is an **FLTK unit**, not a device pixel
(see High-DPI below).

---

## 1. FLTK units and High-DPI

Reference: `documentation/src/drawing.dox` ("What Units Do FLTK Functions Use?"),
`src/Fl.cxx` (`Fl::screen_scale()`), `docs/osissues.html` ("HighDPI support").

- In FLTK 1.4 all public API geometry, font sizes, clipping regions and image
  sizes are **FLTK units**. The library multiplies them by the screen scale
  factor only when drawing: `drawing_units = fltk_units * Fl::screen_scale(n)`.
- Scale factors are per screen (`Fl::screen_scale(int n)` /
  `Fl::screen_scale(int n, float factor)`). Typical values are 1.0 to 2.5.
- On Windows, FLTK applications are "Per-monitor DPI-aware V2" by default and
  react to `WM_DPICHANGED`. The factor is detected from the OS; it can be
  overridden with the `FLTK_SCALING_FACTOR` environment variable or changed at
  runtime with Ctrl/+/-/0 (`Fl::keyboard_screen_scaling()`).
- Do **not** multiply positions or sizes by a DPI factor in shell code, and do
  not read device pixels for layout. Design in FLTK units; FLTK scales the
  whole window.
- Use `fl_measure()` / `Fl_Widget::measure_label()` to size text in FLTK
  units. Use `pixel_w()` / `pixel_h()` only when an API really needs device
  pixels (e.g. OpenGL viewports).
- Images drawn on high-DPI screens are rescaled by FLTK; an `Fl_RGB_Image`
  keeps its source pixels and is drawn at FLTK-unit size.

Shell rule: the 1280x1020 dashboard, the 1024x768 minimum and the 24-unit tab
strip are all FLTK units. Nothing in the shell should hardcode a pixel ratio.

---

## 2. Fl_Group and Fl_Window: `resizable()` and `init_sizes()`

Reference: `FL/Fl_Group.H`, `src/Fl_Group.cxx` (`resizable()`, `init_sizes()`,
`bounds()`, `resize()`), `FL/Fl_Window.H`, `src/Fl_Window.cxx`
(`size_range()`, `default_size_range()`).

### `resizable()`

- `resizable(Fl_Widget*)` defines the box that absorbs size changes. When a
  group is resized, FLTK keeps the distance between the group edges and the
  resizable box, then moves/stretches every child proportionally.
- A child entirely to the right of or below the resizable box is **moved**
  with the new edge; a child between the old and new edges is **stretched**
  proportionally (`Fl_Group::resize()`, "widget resizing code from Francois
  Ostiguy").
- Only one resizable widget per group. The default is the group itself.
- For a top-level window, set the resizable widget to the area that should
  grow. Set `size_range()` after `resizable()` and before `show()` for
  cross-platform correctness (`Fl_Window::size_range()` documentation).
- If a window has no resizable widget it cannot be resized interactively.

### `init_sizes()`

- `init_sizes()` discards the cached initial layout (`bounds_`). The next
  `resize()` snapshots the current positions as the reference layout.
- Call it **once after the final layout is in place**, after setting
  `resizable()`, and before the first user resize. Adding or removing a child
  already resets it automatically.
- Do not rearrange children and then resize without calling `init_sizes()`;
  FLTK will still be using the old reference rectangles and widgets jump.

### Correct order in the shell

1. Build every widget and page.
2. Normalize page geometry (see Fl_Tabs).
3. Choose `resizable()` for each group (innermost first is fine).
4. `init_sizes()` for that group.
5. Choose `resizable()` for the window, then `init_sizes()`.
6. `size_range(minimum_width, minimum_height)`.
7. Resize/center the window if needed.
8. `show()`, then set initial focus.

The current `main.cpp` follows this order in `main()`.

---

## 3. Fl_Tabs geometry

Reference: `FL/Fl_Tabs.H`, `src/Fl_Tabs.cxx` (`tab_height()`, `resize()`,
`draw()`, `client_area()`, `tab_positions()`, `handle()`),
`classFl_Tabs` documentation.

### Children define the tab strip height

`Fl_Tabs::tab_height()` returns the **largest gap** between the children's
bounding box and the upper/lower edges of the tab widget:

```text
top gap    = min(child.y()) - tabs.y()
bottom gap = tabs.y() + tabs.h() - max(child.y() + child.h())
tab_height = top gap if top gap >= bottom gap else -bottom gap
```

A positive value places tabs on top; negative places them at the bottom;
zero means no visible tab strip. When every child has exactly the same
rectangle as the `Fl_Tabs`, both gaps are zero and the tab strip disappears.

**Rule:** every child page of an `Fl_Tabs` must be inset from the tab edge by
at least the label height. Nudglet uses **24 units** (`kTabHeaderHeight`).

**Rule:** all children of one `Fl_Tabs` must have the **same** rectangle and
exactly overlap. A single full-size child collapses the strip for all tabs
because `tab_height()` takes the minimum gap over all children.

**Rule:** leave about 5 units of clear space where the tabs are drawn. FLTK
1.4.x draws a 5-unit selection border below the tab strip and clips the child
area below it. A child that touches the tab strip loses its top pixels.

### Nested tabs

The same rule applies recursively. A nested `Fl_Tabs` inside a page needs its
own children inset. The codebase convention for nested view tabs is
`views_y + 24`.

### `resizable()` on Fl_Tabs

From the `Fl_Tabs` documentation ("Resizing Caveats"):

> To keep the tab height constant during resizing, set the tab widget's
> `resizable()` to one of the tab's child groups.

Setting `tabs->resizable(tabs)` makes the tab strip scale with the widget.
**Rule:** `tabs->resizable(tabs->child(0))`.

### `client_area()`

`Fl_Tabs::client_area(rx, ry, rw, rh, tabh)` returns the rectangle available to
children. If children already exist it returns `child(0)`'s rectangle, so the
first child is the layout reference. `tabh` is only used when there are no
children yet (`0` = auto top, `-1` = auto bottom, positive = fixed top height).

### Overflow

`Fl_Tabs::handle_overflow()` selects `OVERFLOW_COMPRESS` (default),
`OVERFLOW_CLIP`, `OVERFLOW_PULLDOWN` or `OVERFLOW_DRAG`. With many workspace
tabs, `OVERFLOW_PULLDOWN` keeps every tab reachable; the default compression
keeps the selected tab visible but may squeeze the rest. Nudglet currently
keeps the default and relies on the capability list for navigation.

### Runtime pages

Workspace classes construct their page as
`new Fl_Group(tabs.x(), tabs.y(), tabs.w(), tabs.h(), label)`, i.e. exactly the
tab rectangle. `main.cpp` therefore calls `normalize_tab_page_geometry(window)`
after all workspaces are built. It walks the widget tree, and for every
`Fl_Tabs` page that starts at the tab edge it moves the page down by 24 units
while keeping its bottom edge, then calls `init_sizes()` on that page. The
page's widgets keep their coordinates; `Fl_Tabs` clips the child area below the
tab strip so they are not drawn over the tabs.

The static FLUID pages are already inset in `main_ui.fl`; the normalization is
idempotent for them (it only touches pages above `tabs.y() + 24`).

---

## 4. Labels and alignment

Reference: `FL/Enumerations.H` (alignment constants), `src/Fl_Group.cxx`
(`draw_outside_label()`), `src/Fl_Input.cxx` (`Fl_Input::draw()`), `common.html`
("align()").

### Bit values

| Constant | Value | Meaning |
|---|---|---|
| `FL_ALIGN_CENTER` | 0 | centered |
| `FL_ALIGN_TOP` | 1 | top |
| `FL_ALIGN_BOTTOM` | 2 | bottom |
| `FL_ALIGN_LEFT` | 4 | left |
| `FL_ALIGN_RIGHT` | 8 | right |
| `FL_ALIGN_INSIDE` | 16 | label inside the widget |
| `FL_ALIGN_CLIP` | 64 | clip label to widget |
| `FL_ALIGN_WRAP` | 128 | wrap text |
| `FL_ALIGN_TOP_LEFT` | 5 | `TOP \| LEFT` |
| `FL_ALIGN_LEFT_TOP` | 7 | magic "outside left, top" (`TOP \| BOTTOM \| LEFT`) |

`FL_ALIGN_TOP_LEFT` and `FL_ALIGN_LEFT_TOP` are **different**: the latter is a
special "label to the left of the widget" value handled explicitly in
`draw_outside_label()`.

### Outside labels

`Fl_Group::draw_outside_label()` draws a child's label only when it is
non-empty and neither `FL_ALIGN_INSIDE` nor all position bits are clear. It
invents a box outside the widget:

- `FL_ALIGN_TOP` is converted to `FL_ALIGN_BOTTOM` and the box becomes the
  space **above** the widget (`Y = parent.y()`, `H = widget.y() - Y`).
- `FL_ALIGN_BOTTOM` becomes top and uses the space below.
- `FL_ALIGN_LEFT` becomes right and uses `X = parent.x()`,
  `W = widget.x() - X - 3`.
- `FL_ALIGN_RIGHT` becomes left and uses the space to the right.

Consequences:

- **Never use `FL_ALIGN_LEFT` alone on a widget that sits near the window's
  left edge.** The label is right-justified into the space to the left of the
  widget. At `x = 28` with a ~50-unit label there are only ~25 units, so
  "Search" is clipped to its tail, "arch". This is the recurring label defect.
- Use `FL_ALIGN_TOP_LEFT` for labels above controls. If a control must carry
  a side label, leave at least the measured label width plus 3 units.
- A label above a widget needs vertical space: the available box is
  `widget.y() - parent.y()`. If a page is moved down by 24 units, the first
  control must still start far enough below the page top.
- `FL_ALIGN_WRAP` makes multi-line text wrap inside the assigned box.
  `FL_ALIGN_CLIP` cuts it instead. Use wrap for prose, clip for single lines.
- For wrapped prose in an `Fl_Box`, add `FL_ALIGN_TOP` so the text starts at
  the top instead of being vertically centered and clipped at both ends.

### Inputs and choices

`Fl_Input::draw()` draws only the box and the editable text. The label is drawn
by the parent group through `draw_outside_label()`, so the rules above apply.
`Fl_Choice` behaves the same way.

### Accessible labels

FLTK has no separate accessibility name: the widget's `label()` is the name.
Every interactive widget must have a non-empty label or a tooltip. Use
`tooltip()` for static literals and `copy_tooltip()` for generated text.
Displays and previews without a label should get a tooltip describing their
content.

---

## 5. Fl_Browser

Reference: `FL/Fl_Browser_.H`, `FL/Fl_Browser.H`, `src/Fl_Browser.cxx`,
`classFl_Browser_` documentation.

### Type matters for keyboard use

```text
FL_NORMAL_BROWSER = 0
FL_SELECT_BROWSER = 1
FL_HOLD_BROWSER   = 2
FL_MULTI_BROWSER  = 3
```

From the 1.4.5 `Fl_Browser_` documentation:

- `Normal` and `Select` modes **reject keyboard focus**; arrow keys are not
  supported (only scrollbar positioning).
- `Hold` mode accepts focus and Up/Down navigate the selected item.
- `Multi` mode accepts focus; Up/Down move a focus box, Space toggles,
  Enter selects only the current item, Shift/Ctrl extends.

**Rule:** a single-selection capability list must be `FL_HOLD_BROWSER`. The
FLUID default (`type Select`) is wrong for keyboard users. `main.cpp` sets
`capability_browser->type(FL_HOLD_BROWSER)` explicitly.

### Scrollbars

`has_scrollbar()` values are bit flags (`Fl_Browser_::HORIZONTAL = 1`,
`VERTICAL = 2`, `BOTH = 3`, plus `ALWAYS_ON = 4`). Default is `BOTH`; the
scrollbars disappear when the data fits. Use `VERTICAL` when the list is
narrow and horizontal panning would steal space; use `BOTH` when long lines
must be readable.

### Position and visibility

- `vposition()` / `hposition()` are pixel offsets, not line numbers.
- `value(line)` is `select(line)` and does **not** scroll the item into view.
- `make_visible(line)` (or `topline()` / `middleline()` / `bottomline()`)
  scrolls a line into view.
- After programmatically selecting an item (for example from the command
  palette), call `make_visible(value())`.
- After rebuilding the list, `value(0)`, `vposition(0)`, `hposition(0)`
  returns to the first row.

### Fl_Table

The shell does not use `Fl_Table`. Its keyboard behavior is application-defined
in `handle()`, with `row_position()` / `col_position()` for scrolling and
callback context for the selected cell; do not assume arrow-key navigation
without implementing it.

---

## 6. Fl_Text_Display / Fl_Text_Editor

Reference: `FL/Fl_Text_Display.H`, `src/Fl_Text_Display.cxx`
(`wrap_mode()`, `buffer()`, destructor), `classFl_Text_Display`.

### Wrap modes

```text
WRAP_NONE       no wrapping
WRAP_AT_COLUMN  wrap at a character column (wrapMargin = column)
WRAP_AT_PIXEL   wrap at a pixel position (wrapMargin = pixels)
WRAP_AT_BOUNDS  wrap to the widget width
```

`WRAP_AT_BOUNDS` is the right choice for result panes: it re-wraps when the
window is resized. Call `wrap_mode()` again if the text font size changes; the
column width is calculated from the current font.

### Buffer ownership

The display **does not own** the text buffer. The 1.4.5 destructor is explicit:

> The text buffer that the text display displays is a separate entity and is
> not freed, nor are the style buffer or style table.

`buffer(Fl_Text_Buffer*)` only detaches callbacks from the old buffer; it does
not delete it. The caller must:

1. Create the buffer (`new Fl_Text_Buffer`).
2. Attach it with `display->buffer(buffer)`.
3. Delete the buffer after the display is destroyed (or detach it first).

Nudglet creates four buffers in `main()`, attaches them, and deletes them after
`Fl::run()` returns. Do not delete a buffer while a display still points at
it.

### Editor

`Fl_Text_Editor` adds editing and key bindings on top of the same buffer
model. Use `Fl_Text_Display` for read-only output; use `Fl_Text_Editor` only
when the user may edit, and keep the buffer ownership rule identical.

---

## 7. Events, focus and Escape

Reference: `src/Fl.cxx` (`Fl::handle_()`), `src/Fl_Group.cxx`
(`Fl_Group::handle()`), `src/Fl_Window.cxx`.

In the `FL_SHORTCUT` path of `Fl::handle_()`, after every widget and handler
has declined the key, FLTK contains:

```cpp
// make Escape key close windows:
if (event_key()==FL_Escape) {
  wi = modal(); if (!wi) wi = window;
  wi->do_callback(FL_REASON_CANCELLED);
  return 1;
}
```

So Escape does not close a window by itself: it invokes the window callback
with reason `FL_REASON_CANCELLED`. If the window callback is
`close_application`, Escape quits the application. That is the defect.

**Rule:** a window callback must distinguish the close request from Escape:

```cpp
const bool escape = Fl::callback_reason() == FL_REASON_CANCELLED ||
    ((Fl::event() == FL_KEYBOARD || Fl::event() == FL_SHORTCUT) &&
     Fl::event_key() == FL_Escape);
if (escape) { /* cancel work, do not close */ return; }
```

Nudglet's policy in `close_application()`:

- Escape never quits. If an operation is running it requests cancellation.
- The window close button (`FL_REASON_CLOSED`) quits.
- If an operation is still running, ask for confirmation before quitting.

Focus policy:

- Give the most useful control the initial focus after `show()`
  (`search_input->take_focus()`).
- Widgets that need the keyboard should have non-empty labels and be reachable
  with Tab. `FL_HOLD_BROWSER` is focusable; `Normal`/`Select` browsers are not.
- Do not use Escape for destructive actions. Modal dialogs may use it to
  dismiss themselves; that is FLTK's modal behavior and is separate from the
  main window callback.
- `Fl::visible_focus()` controls the focus rectangle; keep the default on.

---

## 8. Shell checklist

When adding or editing a page in `main_ui.fl`:

- [ ] Tab pages are inset 24 units from the `Fl_Tabs` top and share one
      identical rectangle.
- [ ] Nested tabs follow the same rule (`views_y + 24` convention).
- [ ] `resizable()` points at a child widget, never at the `Fl_Tabs` itself.
- [ ] `init_sizes()` is called after the final layout and after `resizable()`.
- [ ] Outside labels use `FL_ALIGN_TOP_LEFT`, never `FL_ALIGN_LEFT` alone near
      an edge.
- [ ] Wrapped prose uses `FL_ALIGN_WRAP` plus `FL_ALIGN_TOP` and enough height.
- [ ] Single-selection lists use `FL_HOLD_BROWSER`; programmatic selection
      calls `make_visible()`.
- [ ] Text displays use `WRAP_AT_BOUNDS` and their buffers are deleted by the
      caller.
- [ ] The window callback ignores Escape and confirms before closing during an
      operation.
- [ ] Every interactive widget has a label or tooltip.
- [ ] All sizes are FLTK units; no manual DPI math.

---

## References

- FLTK 1.4.5 documentation: <https://www.fltk.org/doc-1.4/>
  - `classFl_Tabs`, `classFl_Group`, `classFl_Window`, `classFl_Browser_`,
    `classFl_Browser`, `classFl_Text_Display`, `drawing.html`, `common.html`,
    `osissues.html`, `group__fl__screen.html`.
- FLTK 1.4.5 sources: `FL/Fl_Tabs.H`, `src/Fl_Tabs.cxx`, `FL/Fl_Group.H`,
  `src/Fl_Group.cxx`, `FL/Fl_Window.H`, `src/Fl_Window.cxx`, `FL/Fl.cxx`,
  `FL/Fl_Browser_.H`, `FL/Fl_Browser.H`, `src/Fl_Browser.cxx`,
  `FL/Fl_Text_Display.H`, `src/Fl_Text_Display.cxx`, `FL/Enumerations.H`.
- FLTK Programming Manual, chapters "Coordinates and Layout Widgets",
  "Drawing Things in FLTK", "Common Widgets and Attributes", and
  "Platform-specific Issues".
