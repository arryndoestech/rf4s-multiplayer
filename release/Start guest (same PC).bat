@echo off
rem Start a SECOND game as a guest of the host on this same PC.
rem Start the host first and let it reach its world, then run this and press Story Mode.
rem The guest plays on a copy of the host's saves (rf4mp\guest), never on your own saves.
set RF4MP_MODE=guest
set RF4MP_HOST=127.0.0.1
set RF4MP_NAME=Player 2
start "" "%~dp0rf4mp.exe"
