"""sessionlog.py - merge the RF4S multiplayer logs of several players into one timeline (DESIGN.md 16b).

Usage (Python 3, standard library only; not shipped in the release zip):

    python tools/sessionlog.py [-o merged.html] [--text] INPUT [INPUT ...]

INPUT is any mix of
  - a Ctrl+F12 bug report zip (<game>\\rf4mp\\reports\\bugreport_<role>_<time>.zip),
  - a folder (a player's <game>\\rf4mp or rf4mp\\logs folder, or any folder holding such files;
    searched recursively),
  - a single rf4mp_*.log, session_*.txt or crash / exit report .txt.
Prefix an input with NAME= to name that player's PC in the output (Anna=C:\\from_anna\\bugreport.zip);
otherwise the zip's or folder's name is used.

What it reads: every rf4mp_*.log (each one run of one game), every session_*.txt (the session summary),
every crashes\\crash_*.txt / exit_*.txt. A log that is a copy or an earlier part of another one (the same
log in a zip and in a folder, a kept rf4mp_host-1.log) is read once.

Time: each log line starts with [ms] = GetTickCount() % 1,000,000 of that PC (it wraps every 16.7 minutes),
so the lines of different PCs cannot be compared by it. Builds from 2026-10-22 on write a wall-clock anchor,
"clock: 2026-10-22 18:03:11.250 local, utc+2", when the log opens and before any line that comes 60 s or more
after the last anchor; every line is placed by the anchor before it (or the first one after it), in UTC, so
PCs in different time zones line up. A log without anchors (older builds) is placed backwards from its
file time (the zip entry's or the file's modification time = its last line) and gets a warning: it may be
off by the time between the last line and the file's write, and by a wrap if two lines are more than
16 minutes apart. PC clocks that are not set right shift a whole log; compare a join line on both sides.

Output: one HTML page (default sessionlog.html next to the current folder; --text writes plain text):
warnings about the merge, a table per log (who, role, build, from / to, trouble counts), a table of the
session summaries, then every line of every log in time order, the PC in a coloured column. Lines that
match a known trouble pattern are marked with a short explanation; "Trouble only" hides the rest.
"""
import argparse
import datetime as dt
import html
import io
import os
import re
import sys
import zipfile

TICK_WRAP = 1000000
LINE_RE = re.compile(r'^\[\s*(\d+)\] ?(.*)$')
CLOCK_RE = re.compile(r'^clock: (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}) local, utc([+-])(\d+)(?::(\d\d))?\s*$')
LOG_NAME_RE = re.compile(r'(?:^|[\\/])(rf4mp_([A-Za-z0-9]+?)(?:-(\d+))?\.log)$', re.I)
SUMMARY_RE = re.compile(r'(?:^|[\\/])(session_[^\\/]*\.txt)$', re.I)
CRASH_RE = re.compile(r'(?:^|[\\/])((?:crash|exit)_[^\\/]*?(\d{8}_\d{6})[^\\/]*\.txt)$', re.I)
STAMP_FMT = '%Y%m%d_%H%M%S'

# (severity, regex on the line text, explanation). The first match wins. error / warn / info.
RULES = [
    ('error', r'^CRASH: ', 'The game crashed here; the report named on the line is in rf4mp\\crashes (with a minidump).'),
    ('error', r'^FAULT in ', 'A feature hit an error and switched itself off (fault guard). The line names the module, '
                             'the address as RF4S.exe+RVA and the map; it may restart at the next map change or world load.'),
    ('error', r'\*\*\* BUG SIGNAL \*\*\*', 'The desync check keeps finding this region different: something writes it '
                                           'outside the sync. A bug to fix, not bad luck.'),
    ('error', r'did not fit anywhere and is lost', 'An item was lost (a deposit that had nowhere to go).'),
    ('error', r'^joining failed|^the host refused|^the session is full|^could not reach the host|^the host left while sending'
              r'|^no save folder within|reply named player index'
              r'|^joining from the title: .*(did not answer|refused|is full|before the checks passed|not understood|while connecting)',
     'Joining did not work: this PC played its own saves (or stayed at the title).'),
    ('warn', r'^DISABLED |unexpected', 'The game code at a hook did not look as expected: that feature is off on this PC '
                                        '(another RF4S.exe build, or another mod patched it).'),
    ('warn', r'region table differs', 'The two PCs list different shared regions (different mod builds?): desync checks are off.'),
    ('warn', r'Different mod versions', 'The players run different mod builds; expect problems.'),
    ('warn', r'asking the host for a full snapshot|asks for the world again',
     'A full world snapshot was requested (F9 Resync, a desync that could not be repaired in place, a long drop, '
     'or a world out of step).'),
    ('warn', r'^link to player \d+ quiet for', 'The link went silent; the session is kept up to [mp] link_timeout seconds.'),
    ('warn', r'^player \d+ left \(reason 0\)', 'A player was dropped because the link timed out (no goodbye).'),
    ('warn', r'^events: .*no answer from the host', 'A scene asked the host for its token (or a pay-once answer) and '
                                                    'got none in time; it ran here anyway, so it may have run on two PCs.'),
    ('warn', r'^events: .*(deferred scene .*dropped|stuck at pc|never reported done|table full)',
     'A shared scene was stuck or given up (a token that never came back, a deferred scene dropped).'),
    ('warn', r'^locks: .*(no answer from the host|never opened)', 'A container lock got no answer, or its screen never '
                                                                 'opened; it was released.'),
    ('warn', r'^chests: granted lift .*not possible any more', 'A granted lift claim could not be used; released.'),
    ('warn', r'the game crashed last time', 'The previous run of this game crashed (its report is in rf4mp\\crashes).'),
    ('info', r'^link to player \d+ back after', 'The link came back; queued messages were delivered in order.'),
    ('info', r'^player \d+ (joined|left)|^connected as player|joining from the title: connected|: leaving the session'
             r'|^the host left', 'A player joined or left.'),
    ('info', r'^rf4mp build ', 'This game started (the mod build).'),
    ('info', r'^session summary: ', 'The session summary was written.'),
]
RULES = [(sev, re.compile(rx), why) for sev, rx, why in RULES]
DESYNC_DIFF_RE = re.compile(r'^desync: (?:player (\d+): )?(\S+) \+0x[0-9A-Fa-f]+\.\.\+0x[0-9A-Fa-f]+ \(\d+ B\) differs')
SEV_ORDER = {'error': 0, 'warn': 1, 'info': 2}


class Line:
    __slots__ = ('tick', 'text', 'utc', 'stream', 'sev', 'why', 'order')

    def __init__(self, tick, text):
        self.tick, self.text = tick, text
        self.utc = None
        self.stream = None
        self.sev = self.why = None
        self.order = 0


class Stream:
    """One log file (one run of one game on one PC)."""

    def __init__(self, source, name, text, mtime_utc, mtime_naive):
        self.source, self.name = source, name
        m = LOG_NAME_RE.search(name)
        self.role = m.group(2) if m else '?'
        self.lines = []
        self.mtime_utc, self.mtime_naive = mtime_utc, mtime_naive
        self.anchored = False
        self.offset = None   # minutes east of UTC, from the anchors
        self.player = ''
        self.build = ''
        self.warn = []
        self.raw = text
        for raw in text.splitlines():
            m = LINE_RE.match(raw)
            if m:
                self.lines.append(Line(int(m.group(1)), m.group(2)))
            elif raw.strip() and self.lines:
                self.lines[-1].text += ' | ' + raw.strip()
        for ln in self.lines:
            if not self.player:
                m = re.match(r'^hud: name "([^"]*)"', ln.text)
                if m:
                    self.player = m.group(1)
            if not self.build:
                m = re.match(r'^rf4mp build (\S+)', ln.text)
                if m:
                    self.build = m.group(1)
        self.label = ''

    def anchors(self):
        out = []
        for i, ln in enumerate(self.lines):
            m = CLOCK_RE.match(ln.text)
            if m:
                local = dt.datetime.strptime(m.group(1), '%Y-%m-%d %H:%M:%S.%f')
                off = int(m.group(3)) * 60 + int(m.group(4) or 0)
                if m.group(2) == '-':
                    off = -off
                out.append((i, local - dt.timedelta(minutes=off), off))
        return out

    def place(self, fallback_offset):
        anc = self.anchors()
        if anc:
            self.anchored = True
            self.offset = anc[-1][2]
            ai = 0
            for i, ln in enumerate(self.lines):
                while ai + 1 < len(anc) and anc[ai + 1][0] <= i:
                    ai += 1
                k, utc, _ = anc[ai]
                ta = self.lines[k].tick
                if k <= i:
                    ln.utc = utc + dt.timedelta(milliseconds=(ln.tick - ta) % TICK_WRAP)
                else:   # before the first anchor
                    ln.utc = utc - dt.timedelta(milliseconds=(ta - ln.tick) % TICK_WRAP)
            return
        # no anchors: backwards from the file time (= the last line)
        if self.mtime_utc is not None:
            end = self.mtime_utc
            how = 'its file time'
        elif self.mtime_naive is not None:
            off = fallback_offset if fallback_offset is not None else local_offset_minutes()
            end = self.mtime_naive - dt.timedelta(minutes=off)
            how = 'its zip entry time (read as utc%+d h)' % (off // 60)
        else:
            end = dt.datetime(2000, 1, 1)
            how = 'nothing (no time known)'
        self.warn.append('%s has no clock lines (a build before 2026-10-22?): placed backwards from %s; it may be off '
                         'by minutes, and by 16.7 minutes for every gap of more than that between two lines.' % (self.label, how))
        t = end
        for i in range(len(self.lines) - 1, -1, -1):
            self.lines[i].utc = t
            if i:
                t = t - dt.timedelta(milliseconds=(self.lines[i].tick - self.lines[i - 1].tick) % TICK_WRAP)


class Summary:
    def __init__(self, source, name, text):
        self.source, self.name = source, name
        self.kv = {}
        for raw in text.splitlines():
            if ': ' in raw:
                k, v = raw.split(': ', 1)
                self.kv.setdefault(k.strip(), v.strip())

    def get(self, k, d=''):
        return self.kv.get(k, d)

    def count(self, k):
        return self.get(k, '0').split(' ')[0]


class Crash:
    def __init__(self, source, name, text, stamp):
        self.source, self.name, self.text = source, name, text
        self.local = dt.datetime.strptime(stamp, STAMP_FMT)
        first = ''
        for raw in text.splitlines():
            if re.match(r'^(Exception|Exit code|Code|exception)', raw.strip()) or 'xception' in raw:
                first = raw.strip()
                break
        self.what = first or (text.strip().splitlines() or [''])[0]


def local_offset_minutes():
    return int(round(dt.datetime.now().astimezone().utcoffset().total_seconds() / 60.0))


def utc_of_file(path):
    return dt.datetime.fromtimestamp(os.path.getmtime(path), dt.timezone.utc).replace(tzinfo=None)


def decode(b):
    for enc in ('utf-8', 'cp1252', 'latin-1'):
        try:
            return b.decode(enc)
        except UnicodeDecodeError:
            pass
    return b.decode('latin-1', 'replace')


def collect(inputs):
    """-> list of (source, kind, name, text, mtime_utc, mtime_naive)"""
    files = []
    for arg in inputs:
        label = None
        m = re.match(r'^([^=\\/:]+)=(.+)$', arg)
        if m and not os.path.exists(arg):
            label, arg = m.group(1), m.group(2)
        if not os.path.exists(arg):
            print('sessionlog: %s: not found' % arg, file=sys.stderr)
            continue
        if os.path.isfile(arg) and zipfile.is_zipfile(arg):
            src = label or os.path.splitext(os.path.basename(arg))[0]
            with zipfile.ZipFile(arg) as z:
                for zi in z.infolist():
                    kind = kind_of(zi.filename)
                    if kind:
                        files.append((src, kind, zi.filename, decode(z.read(zi)), None, dt.datetime(*zi.date_time)))
        elif os.path.isdir(arg):
            src = label or folder_label(arg)
            for dirpath, _dirs, names in os.walk(arg):
                for n in sorted(names):
                    p = os.path.join(dirpath, n)
                    kind = kind_of(p)
                    if kind:
                        with open(p, 'rb') as f:
                            files.append((src, kind, os.path.relpath(p, arg), decode(f.read()),
                                          utc_of_file(p), None))
        else:
            kind = kind_of(arg)
            if not kind:
                print('sessionlog: %s: not a log, summary or crash report' % arg, file=sys.stderr)
                continue
            src = label or folder_label(os.path.dirname(os.path.abspath(arg)))
            with open(arg, 'rb') as f:
                files.append((src, kind, os.path.basename(arg), decode(f.read()),
                              utc_of_file(arg), None))
    return files


def folder_label(path):
    parts = [p for p in os.path.abspath(path).replace('\\', '/').split('/') if p]
    while parts and parts[-1].lower() in ('logs', 'rf4mp', 'kept', 'crashes'):
        parts.pop()
    return parts[-1] if parts else path


def kind_of(name):
    if LOG_NAME_RE.search(name):
        return 'log'
    if SUMMARY_RE.search(name):
        return 'summary'
    if CRASH_RE.search(name):
        return 'crash'
    return None


def dedupe(streams):
    """Drop a log that equals, or is an earlier part of, another one (the same run read twice)."""
    keep = []
    norm = [(s, '\n'.join(l.text for l in s.lines)) for s in streams]
    norm.sort(key=lambda x: -len(x[1]))
    for s, t in norm:
        dup = None
        for k, kt in keep:
            if kt.startswith(t):
                dup = k
                break
        if dup is None:
            keep.append((s, t))
        else:
            dup.warn.append('%s / %s is the same run as %s / %s (read once)' % (s.source, s.name, dup.source, dup.name))
    return [s for s, _ in keep]


def classify(streams):
    for s in streams:
        seen = {}
        for ln in s.lines:
            for sev, rx, why in RULES:
                if rx.search(ln.text):
                    ln.sev, ln.why = sev, why
                    break
            m = DESYNC_DIFF_RE.match(ln.text)
            if m:
                key = (m.group(1), m.group(2))
                seen[key] = seen.get(key, 0) + 1
                n = seen[key]
                if n > 2:
                    ln.sev = 'error'
                    ln.why = ('Region %s differed for the %d%s time%s: it keeps going out of step (repairs do not hold); '
                              'something writes it outside the sync.' % (m.group(2), n, ordinal(n),
                                                                        ' with player %s' % m.group(1) if m.group(1) else ''))
                elif not ln.sev:
                    ln.sev, ln.why = 'info', 'The desync check found region %s different; it is repaired in place.' % m.group(2)


def ordinal(n):
    return 'th' if 10 <= n % 100 <= 20 else {1: 'st', 2: 'nd', 3: 'rd'}.get(n % 10, 'th')


def fmt_time(utc, off):
    if utc is None:
        return '?'
    t = utc + dt.timedelta(minutes=off)
    return t.strftime('%Y-%m-%d %H:%M:%S.') + '%03d' % (t.microsecond // 1000)


def zone_name(off):
    if off == 0:
        return 'UTC'
    h, m = divmod(abs(off), 60)
    return 'utc%s%d%s' % ('-' if off < 0 else '+', h, ':%02d' % m if m else '')


def build(inputs):
    files = collect(inputs)
    streams, summaries, crashes = [], [], []
    for src, kind, name, text, mu, mn in files:
        if kind == 'log':
            streams.append(Stream(src, name, text, mu, mn))
        elif kind == 'summary':
            summaries.append(Summary(src, name, text))
        else:
            crashes.append(Crash(src, name, text, CRASH_RE.search(name).group(2)))
    streams = [s for s in streams if s.lines]
    dropped_warn = []
    before = list(streams)
    streams = dedupe(streams)
    for s in before:
        if s not in streams:
            continue
        dropped_warn.extend(w for w in s.warn)
        s.warn = []
    # offsets: a source's anchored logs give its zone (for zip times and crash stamps)
    src_off = {}
    for s in streams:
        anc = s.anchors()
        if anc:
            src_off.setdefault(s.source, anc[-1][2])
    for i, s in enumerate(sorted(streams, key=lambda s: (s.source, s.role, s.name))):
        s.label = '%s %s%s' % (s.source, s.role, ' (%s)' % s.player if s.player else '')
    for s in streams:
        s.place(src_off.get(s.source))
    classify(streams)
    offs = {s.offset for s in streams if s.anchored}
    disp = offs.pop() if len(offs) == 1 else (0 if offs else local_offset_minutes())
    events = []
    for si, s in enumerate(streams):
        for k, ln in enumerate(s.lines):
            ln.stream = si
            ln.order = k
            events.append(ln)
    crash_events = []
    for c in crashes:
        off = src_off.get(c.source, local_offset_minutes())
        ln = Line(0, '%s: %s' % (c.name, c.what))
        ln.utc = c.local - dt.timedelta(minutes=off)
        ln.sev, ln.why = 'error', ('A crash report (rf4mp\\crashes): the game ended here. Its stack and the last log lines are '
                                   'in the file; time from its name (%s).' % zone_name(off))
        ln.stream = -1
        ln.order = 0
        crash_events.append((c, ln))
        events.append(ln)
    events.sort(key=lambda l: (l.utc or dt.datetime.min, l.stream, l.order))
    warns = dropped_warn + [w for s in streams for w in s.warn]
    return streams, summaries, crash_events, events, warns, disp


COLORS = ['#2563eb', '#16a34a', '#d97706', '#9333ea', '#dc2626', '#0891b2', '#65a30d', '#db2777', '#4b5563', '#7c3aed']


def counts(s):
    c = {'error': 0, 'warn': 0}
    for ln in s.lines:
        if ln.sev in c:
            c[ln.sev] += 1
    return c


def write_html(path, streams, summaries, crash_events, events, warns, disp):
    e = html.escape
    out = io.StringIO()
    w = out.write
    w('<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">'
      '<title>RF4S session timeline</title><style>'
      ':root{--bg:#fff;--fg:#1f2328;--mut:#656d76;--line:#d0d7de;--err:#fde2e1;--warn:#fff4d6;--info:#eef4ff}'
      '@media (prefers-color-scheme:dark){:root{--bg:#0d1117;--fg:#e6edf3;--mut:#8b949e;--line:#30363d;--err:#4a1c1c;'
      '--warn:#3d3214;--info:#15233b}}'
      'body{background:var(--bg);color:var(--fg);font:13px/1.4 system-ui,Segoe UI,sans-serif;margin:16px}'
      'h1{font-size:18px}h2{font-size:15px;margin-top:24px}table{border-collapse:collapse}'
      'td,th{border:1px solid var(--line);padding:3px 6px;vertical-align:top;text-align:left}'
      '.tl td{border:none;border-bottom:1px solid var(--line);font-family:Consolas,monospace;font-size:12px}'
      '.tl td.t{white-space:nowrap;color:var(--mut)}.tl td.s{white-space:nowrap;font-weight:600}'
      'tr.error{background:var(--err)}tr.warn{background:var(--warn)}tr.info{background:var(--info)}'
      '.why{font-family:system-ui,sans-serif;color:var(--mut);font-size:12px}.mut{color:var(--mut)}'
      'body.only tr.plain{display:none}.wrap{overflow-x:auto}'
      '</style></head><body>')
    w('<h1>RF4S multiplayer session timeline</h1>')
    w('<p class="mut">Times in %s. %d log(s), %d session summar%s, %d crash / exit report(s), %d lines. '
      'Made by tools/sessionlog.py on %s.</p>' % (e(zone_name(disp)), len(streams), len(summaries),
                                                  'y' if len(summaries) == 1 else 'ies', len(crash_events), len(events),
                                                  dt.datetime.now().strftime('%Y-%m-%d %H:%M')))
    if warns:
        w('<h2>About the merge</h2><ul>')
        for x in warns:
            w('<li>%s</li>' % e(x))
        w('</ul>')
    w('<h2>Logs (one row per game run)</h2><div class="wrap"><table><tr><th>PC / log</th><th>role</th><th>player</th>'
      '<th>build</th><th>from</th><th>to</th><th>clock lines</th><th>errors</th><th>warnings</th></tr>')
    for si, s in enumerate(streams):
        c = counts(s)
        t0 = s.lines[0].utc if s.lines else None
        t1 = s.lines[-1].utc if s.lines else None
        w('<tr><td><span style="color:%s">&#9632;</span> %s<br><span class="mut">%s</span></td><td>%s</td><td>%s</td><td>%s</td>'
          '<td>%s</td><td>%s</td><td>%s</td><td>%d</td><td>%d</td></tr>' % (
              COLORS[si % len(COLORS)], e(s.source), e(s.name), e(s.role), e(s.player or '?'), e(s.build or '?'),
              e(fmt_time(t0, disp)), e(fmt_time(t1, disp)), 'yes' if s.anchored else 'no', c['error'], c['warn']))
    w('</table></div>')
    if summaries:
        keys = [('role', 'role'), ('this_player', 'player'), ('started', 'started'), ('state', 'state'),
                ('end_reason', 'end'), ('length_s', 'length s'), ('players_seen', 'others'), ('faults', 'faults'),
                ('desync_differences', 'desync diffs'), ('desync_bug_signals', 'bug signals'), ('resyncs', 'resyncs'),
                ('link_drops', 'drops'), ('join_failures', 'join fails'), ('scene_timeouts', 'scene timeouts'),
                ('unexpected', 'unexpected')]
        w('<h2>Session summaries (session_*.txt)</h2><div class="wrap"><table><tr><th>PC / file</th>')
        for _k, h in keys:
            w('<th>%s</th>' % e(h))
        w('<th>players</th><th>desync regions</th></tr>')
        for sm in sorted(summaries, key=lambda x: x.get('started')):
            w('<tr><td>%s<br><span class="mut">%s</span></td>' % (e(sm.source), e(sm.name)))
            for k, _h in keys:
                v = sm.count(k) if k in ('faults', 'desync_differences', 'desync_bug_signals', 'resyncs', 'link_drops',
                                         'join_failures', 'scene_timeouts', 'unexpected') else sm.get(k, '-')
                w('<td>%s</td>' % e(v or '-'))
            pl = '<br>'.join(e('%s: %s' % (k, v)) for k, v in sm.kv.items() if re.match(r'^player\.\d+$', k))
            w('<td>%s</td><td>%s</td></tr>' % (pl or '-', e(sm.get('desync_regions', '-'))))
        w('</table></div>')
    w('<h2>Timeline</h2><p><label><input type="checkbox" id="only" onchange="document.body.classList.toggle(\'only\',this.checked)">'
      ' Trouble only (errors and warnings)</label></p>')
    w('<div class="wrap"><table class="tl">')
    for ln in events:
        if ln.stream >= 0:
            s = streams[ln.stream]
            who = '<span style="color:%s">%s %s</span>' % (COLORS[ln.stream % len(COLORS)], e(s.source), e(s.role))
        else:
            who = '<span>crash</span>'
        cls = ln.sev if ln.sev in ('error', 'warn') else ('info' if ln.sev == 'info' else 'plain')
        if cls == 'info':
            cls = 'info plain'
        why = '<div class="why">%s: %s</div>' % (e(ln.sev), e(ln.why)) if ln.why else ''
        w('<tr class="%s"><td class="t">%s</td><td class="s">%s</td><td>%s%s</td></tr>' % (
            cls, e(fmt_time(ln.utc, disp)), who, e(ln.text), why))
    w('</table></div></body></html>')
    with open(path, 'w', encoding='utf-8') as f:
        f.write(out.getvalue())


def write_text(path, streams, summaries, crash_events, events, warns, disp):
    out = []
    out.append('RF4S multiplayer session timeline (times in %s)' % zone_name(disp))
    for x in warns:
        out.append('note: ' + x)
    out.append('')
    for si, s in enumerate(streams):
        c = counts(s)
        out.append('[%d] %s / %s: role %s, player %s, build %s, %s .. %s, clock lines %s, errors %d, warnings %d' % (
            si + 1, s.source, s.name, s.role, s.player or '?', s.build or '?', fmt_time(s.lines[0].utc, disp),
            fmt_time(s.lines[-1].utc, disp), 'yes' if s.anchored else 'no', c['error'], c['warn']))
    for sm in summaries:
        out.append('summary %s / %s: %s %s started %s, %s %s, faults %s, desync diffs %s, resyncs %s, drops %s, join fails %s' % (
            sm.source, sm.name, sm.get('role'), sm.get('this_player'), sm.get('started'), sm.get('state'),
            sm.get('end_reason'), sm.count('faults'), sm.count('desync_differences'), sm.count('resyncs'),
            sm.count('link_drops'), sm.count('join_failures')))
    out.append('')
    for ln in events:
        tag = '[%d]' % (ln.stream + 1) if ln.stream >= 0 else '[crash]'
        mark = {'error': '!! ', 'warn': ' ! '}.get(ln.sev, '   ')
        out.append('%s %s %s%s' % (fmt_time(ln.utc, disp), tag, mark, ln.text))
        if ln.why and ln.sev in ('error', 'warn'):
            out.append('%s       ^ %s' % (' ' * 23, ln.why))
    with open(path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(out) + '\n')


def main(argv=None):
    ap = argparse.ArgumentParser(description='Merge RF4S multiplayer logs of several players into one timeline.')
    ap.add_argument('inputs', nargs='+', help='bug report zips, folders, or single log / summary / crash files (NAME=path names a PC)')
    ap.add_argument('-o', '--output', help='output file (default sessionlog.html, or sessionlog.txt with --text)')
    ap.add_argument('--text', action='store_true', help='plain text instead of HTML')
    a = ap.parse_args(argv)
    streams, summaries, crash_events, events, warns, disp = build(a.inputs)
    if not streams and not summaries and not crash_events:
        print('sessionlog: nothing found in the inputs', file=sys.stderr)
        return 1
    path = a.output or ('sessionlog.txt' if a.text else 'sessionlog.html')
    (write_text if a.text else write_html)(path, streams, summaries, crash_events, events, warns, disp)
    errs = sum(1 for l in events if l.sev == 'error')
    wrn = sum(1 for l in events if l.sev == 'warn')
    print('sessionlog: %d log(s), %d summar%s, %d crash report(s), %d lines (%d errors, %d warnings) -> %s' % (
        len(streams), len(summaries), 'y' if len(summaries) == 1 else 'ies', len(crash_events), len(events), errs, wrn, path))
    for x in warns:
        print('  note: ' + x)
    return 0


if __name__ == '__main__':
    sys.exit(main())
