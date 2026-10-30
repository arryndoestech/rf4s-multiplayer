@echo off
rem Start ANOTHER guest game on this same PC (guest number 2; "Start guest (same PC).bat" is number 1).
rem Start the host first and let it reach its world, then the guests one after another, each pressing Story Mode.
rem This game keeps its own player identity, its own copy of the host's files (rf4mp\guest2) and its own log
rem (rf4mp_guest2.log); it never touches your own saves.
rem RF4MP_MODE makes rf4mp.exe skip its window. The window does the same with "Join a game" > Extra game on this PC > guest 2.
set RF4MP_MODE=guest
set RF4MP_HOST=127.0.0.1
set RF4MP_GUEST_SLOT=2
set RF4MP_NAME=Player 3
start "" "%~dp0rf4mp.exe"
