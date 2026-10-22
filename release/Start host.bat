@echo off
rem Start this game as the HOST (on your own saves). Start it first and load your save.
rem RF4MP_MODE makes rf4mp.exe skip its window; rf4mp.ini is left as it is (the window's "Host a game" saves into it).
set RF4MP_MODE=host
start "" "%~dp0rf4mp.exe"
