# Seamless mode: the guest's windows on the host's desktop

Design for 0.7.0 (owner, 2026-12-28: "drag and drop and a seamless
mode"). In seamless mode the VM window loses its frame, lies over the
host's desktop at the guest screen's size, and shows only the parts of
the guest screen where the guest has windows. The host's desktop, its
other programs and its taskbar show through everywhere else. The guest
still draws one framebuffer; vslop only clips the window that shows it.

Status: a first version for Windows hosts, with Windows guests and
Linux guests on X11. Wayland guests cannot take part (below).

## Pieces

    guest                                   host (vslop.exe)
    -----                                   ----------------
    vslop-agent                             src/ctl/agent.c
      Windows: EnumWindows + DWM bounds       keeps the latest list (lock)
      X11: wmctrl -lG (_NET_CLIENT_LIST)      |
      |  WIN_LIST (rectangles)                v
      +----- virtio-serial port ----->     src/ui_seamless.h (pure: list ->
                                             clipped rectangles, changed?)
                                              |
                                              v
                                           src/seam_win.h: WS_POPUP window
                                             where the picture was, SetWindowRgn
                                             with the union of the rectangles

## Protocol (agent protocol 3, docs/GUEST_AGENT.md)

Two message types and one caps bit, under the stability rules of
docs/GUEST_AGENT.md "Stable since 0.4" (new types, a new caps bit; an
older peer ignores both):

| type | name      | body | direction |
|------|-----------|------|-----------|
| 15   | WIN_WATCH | u32 on (0 or 1) | host |
| 16   | WIN_LIST  | u32 seq, u16 screen width, u16 screen height, u16 count (0..64), u16 0, then per window i32 x, i32 y, u32 width, u32 height | guest |

- caps 256 (`AGP_CAP_WINDOWS`, guest): the agent can report its windows.
- The host sends WIN_WATCH 1 when seamless mode starts (and again to a
  new session while it is on), WIN_WATCH 0 when it ends. The guest sends
  WIN_LIST only between the two: at once, then whenever the list
  changed (the Windows agent polls every 200 ms, the Linux agent every
  500 ms).
- Rectangles are guest screen pixels, the top-level windows' outer
  bounds. Their order carries nothing: the host shows the union, so the
  stacking order does not matter (a window behind another is covered by
  it in the guest's own picture anyway).
- No titles, classes or process names are sent: the host needs only
  geometry, and a window list with titles would leak what the guest user
  is doing to anything reading the host's memory or logs.

The host's parser (`agp_parse_winlist()`) is strict: the body length is
exactly 12 + 16 * count, count at most 64 (`AGP_WIN_MAX`), the screen
1..16384 pixels each way; a rectangle with no area is dropped, one
partly off the screen is clipped to it, one wholly off is dropped. A
malformed WIN_LIST ends the session as any malformed message does. A
WIN_LIST while the host is not watching is dropped (counted, as unasked
answers are).

## The guest side

**Windows** (vslop-agent.exe, the desktop agent; the service relays
WIN_WATCH and WIN_LIST over its pipe like the file frames): a 200 ms
timer while watching. `EnumWindows` walks the top-level windows; a window
counts when it is visible (`IsWindowVisible`), not minimized
(`IsIconic`), not cloaked (`DwmGetWindowAttribute(DWMWA_CLOAKED)`: UWP
windows on another virtual desktop, suspended Store apps), and not the
desktop (`Progman`, `WorkerW`). Its rectangle is
`DWMWA_EXTENDED_FRAME_BOUNDS` (the visible frame, without Windows 10/11's
invisible resize borders), else `GetWindowRect`. The agent is
per-monitor DPI aware so the numbers are physical pixels, the same ones
as the framebuffer. The taskbar (`Shell_TrayWnd`) is a top-level window
and is included, so the guest's Start button and tray stay reachable.

**Linux on X11** (every 500 ms): `wmctrl -lG` lists `_NET_CLIENT_LIST`
with each window's desktop; `wmctrl -d` says which desktop is current. A
window counts when it is on the current desktop or sticky (desktop -1,
such as panels and docks). Where it is comes from `xwininfo -root -tree`,
not from wmctrl, which adds a window's offset in its parent twice (a
GNOME window at 70,27 is listed at 140,54). `xprop -id` is asked for a new
window, for one whose size changed, and for one more window each poll in
turn: the frame around it (`_NET_FRAME_EXTENTS`) is added, its shadow
(`_GTK_FRAME_EXTENTS`) is cut off, and minimized windows and the file
manager's desktop windows (one per monitor) are left out. The screen size
comes from `xwininfo -root`, asked every tenth poll. The agent runs these
as programs (it is a static binary without Xlib) and parses their text in
`tools/guest-agent/winlist_x11.h`; install.sh installs wmctrl, xwininfo
and xprop with the clipboard tool.

**Linux on Wayland**: not possible. A Wayland compositor gives no client
the other clients' windows or their positions (by design; there is no
`_NET_CLIENT_LIST`), and GNOME and KDE offer no common protocol for it.
The agent does not name caps 256 when `WAYLAND_DISPLAY` is set or the
session type is wayland (or wmctrl or xwininfo is missing), and seamless
mode then says the guest agent cannot report its windows. XWayland lists only X11 programs,
so it is not used either.

## The host side (Windows)

Entering seamless mode (View > Seamless mode, or the host key + S):
1. It needs a connected agent naming caps 256; otherwise the title says
   why (no agent, old guest tools, Wayland) and nothing changes.
2. The window's placement and style are saved (as full screen does), the
   menu bar goes, the style becomes `WS_POPUP` and the window takes the
   guest screen's size (no scaling: guest pixel = host pixel, so the
   pointer maps one to one) at the place where the guest's picture was
   ("Where the picture lies" below).
3. `WIN_WATCH 1`. Until the first list arrives the whole screen shows.
4. Each list (the window's 33 ms timer asks the agent module for a new
   one by generation): the rectangles become one region (`CreateRectRgn`
   + `CombineRgn(RGN_OR)`), clipped to the window, and
   `SetWindowRgn(hwnd, rgn, TRUE)`. Windows owns the region after that.
   An unchanged list is not applied again.

Leaving it (the same command, the host key + S, or by itself): the
region is removed (`SetWindowRgn(NULL)`), style, menu and placement
come back (moved along if the picture was moved), `WIN_WATCH 0`. vslop leaves seamless mode by itself when the
agent disconnects or stops naming caps 256, when the guest screen
changes size (the window would no longer match), when the guest stops
reading its tablet, and on View > Fit. Full screen is greyed while it is
on.

**Where the picture lies** (`ui_seam_place()`, `ui_seam_keep()`).
- Starting, the guest's first pixel stays where it is on the screen; a
  picture that was scaled (a resized or maximized window, full screen)
  keeps its centre. Then the guest screen is shifted, as little as
  needed, to lie on the monitor the window is on: inside the work area
  where it fits, so that the guest's taskbar is not under the host's;
  else inside the monitor; larger than the monitor, it covers it and the
  rest is off its edge.
- The host key + dragging with the left button, on any guest window,
  moves the whole picture (`ui_seam_drag()`, `seam_msg()`). From the press
  to the button-up everything is the window's: the guest gets no click,
  move, wheel or key of it, and a button it held is let go there. The host
  key may be let go first, and letting it go is not a tap. Esc puts the
  picture back (let Right Ctrl go first: Windows takes Ctrl+Esc for its
  Start menu). A lost capture or focus, or seamless mode ending, leaves
  the picture where it is, and the button-up still to come is eaten. The
  region is relative to the window, so window lists go on being applied.
  The host key may go down while another program has the focus: the press
  takes it over. Not the Windows key: Windows has seen that one and would
  open its Start menu, so a guest window must have the focus first.
- 48 pixels each way of some guest window stay in a monitor's work area
  (all of a smaller window). When the guest closes the last window in
  reach, or a monitor goes, the picture moves the shortest way back.
- Ending, the normal window comes back at its size: where it was, or if
  the picture was moved, moved with it and then wholly onto the monitor; a
  maximized one is maximized on the picture's monitor. While that window
  is not moved or resized, seamless mode starts again at the picture's
  last place.

**Input.** Windows hit-tests against the region: a click outside the
guest's windows goes to whatever host window is below, a click inside
goes to vslop and from there to the guest as usual, at the same
coordinates (client = guest pixels). The keyboard goes to the guest
while the vslop window has the focus, as always; clicking a host window
gives the focus to it. The pointer is never captured in seamless mode
(capture is released on entering); it needs the USB or virtio tablet
(absolute positions), and with only a PS/2 mouse seamless mode refuses.
Rectangles reach the window by the WM_TIMER tick that also updates the
title (about 30 a second).
The host key works while vslop has the focus; vslop's button on the
host's taskbar gives it the focus back from anywhere.

**The taskbar.** The host's taskbar stays the host's: vslop is one
window there, as before. The guest's own taskbar is a guest window like
any other and shows where the guest puts it (at the bottom of the guest
screen, wherever that lies on the host's). Guest windows get no buttons of their own on the
host's taskbar in this version; they are regions of one host window, so
Alt+Tab on the host switches to vslop as a whole.

**Several monitors.** Seamless mode starts on the one monitor the vslop
window is on. The picture is one window, as large as the guest screen, and
may be dragged to another monitor or lie across several; nothing clips it
to one (a guest screen larger than the monitor reaches onto its
neighbour, and dragging brings the rest into view). Moving single guest
windows to another host monitor needs the guest to have several screens (virtio-gpu scanouts,
the 0.7.0 multi-monitor work); then each scanout gets its own seamless
window on its own monitor, each with its own region. Not in this
version.

**DPI.** vslop.exe does not declare DPI awareness (vslop.manifest), so
Windows itself enlarges its windows on a monitor at 150 %, this one too,
and gives vslop sizes and positions in unscaled pixels. Seamless mode adds
no scaling of its own.

## Limits of the first version

- Windows hosts only (the Linux host's SDL window has no shaped-window
  call that works on Wayland hosts either).
- Rectangles only: rounded corners and drop shadows of guest windows
  show the guest's desktop colour in the corners; transparent and
  irregular windows show their bounding box.
- 64 windows at most (more: the 64 the guest lists first; the list
  stays valid).
- A window minimized in an X11 guest keeps its rectangle until its turn
  to be asked comes (half a second per open window at most); a window on
  another workspace is left out.
- Menus and tooltips of X11 guests are override-redirect windows, not in
  `_NET_CLIENT_LIST`: they show only where they overlap a listed window.
  (Windows guests list their menus as top-level windows and show them.)
- Up to 200 ms (plus the window's 33 ms timer) between a guest window
  moving and the region following it: a dragged window's new part
  appears a moment late.
- No per-window host taskbar buttons, no host Alt+Tab per guest window,
  no host-side window titles.

## Security

The attacker is the guest (docs/CODING.md 2). What it controls: the
rectangles and their number. What it can do with them: shape the vslop
window within its own rectangle, the guest screen's size, which the user
placed - nothing it could not already show in its own framebuffer. By
closing every window in reach it can make the picture shift back onto a
screen, no further than needed. Bounds: at most 64 rectangles,
each clipped to the window, one region built per changed list; the host
keeps only the latest list (no queue), so a guest flooding WIN_LIST
costs one parse each and at most one region per 33 ms tick. A guest
could draw a fake host dialog inside a rectangle; it can do the same in
full screen today, and vslop's own title-bar note and taskbar button
stay the host's. The host sends nothing but on/off; no host window
information goes to the guest.

## Tests

- `tests/test_agent.sh`: the WIN_LIST codec with hostile bodies
  (lengths, counts, screens of 0 and too large, rectangles off screen,
  overflowing sums), the host keeping only lists it asked for, WIN_WATCH
  sent again after a reconnect, `ui_seamless.h`'s clipping, change
  detection, placing and drag; the wmctrl output parser with hostile text.
- `tests/fuzz/fuzz_agent.c`: WIN_LIST with fuzzed fields.
- `tests/test_vmwin.sh` (Wine): View > Seamless mode in the menu, greyed
  without an agent that can, the host key + S; `tests/test_seam_win.c`:
  the window's place on and off, the host key + drag with sent messages.
- On the bench (WHP): a Windows 11 guest and an Ubuntu X11 guest with
  the 0.7 guest tools, seamless on and off, windows moved, the guest's
  taskbar, clicks through to the host's desktop.
