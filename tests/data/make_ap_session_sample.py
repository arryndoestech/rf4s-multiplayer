"""Builds tests/data/ap_session_sample.json: the ap_session.json (format 1) an Archipelago client of the
Rune Factory 4 apworld v0.4.0 would write for a typical seed (DESIGN.md section 3 "Archipelago session").

    python -I make_ap_session_sample.py <apworld rune4 folder> <RF4S.exe> <out.json>

The patch bytes and cave code come from the apworld's own game_patches.py (its byte builders run with a
fake client context: doctor option on, skill EXP x4, EXP x2, dating option on, friendship x4, chest
shuffle 1, a fake cave address); `original` is read from RF4S.exe (read only, RVA -> file offset by the PE
section table), as the client's Patch.original_bytes would hold on an unpatched game. The chest table is
the real one from RF4S.exe, shuffled with a fixed seed. Nothing is written but the out file (and a
chest_loot.json in a temporary folder that is removed again)."""
import json, os, random, shutil, struct, sys, tempfile, types

APW, EXE, OUT = sys.argv[1], sys.argv[2], sys.argv[3]
HOST_BASE = 0x7FF6_1A2B_0000          # a host's image base (ASLR): only the 8-byte addresses in caves use it
CAVE = 0x0000_01F4_C0A0_0000          # the host client's pc_alloc_mem result (extra_routine_ptr)

exe = open(EXE, 'rb').read()
pe = struct.unpack_from('<I', exe, 0x3C)[0]
nsec = struct.unpack_from('<H', exe, pe + 6)[0]
opt = struct.unpack_from('<H', exe, pe + 20)[0]
sections = []
for i in range(nsec):
    o = pe + 24 + opt + 40 * i
    vsize, va, rsize, raw = struct.unpack_from('<IIII', exe, o + 8)
    sections.append((va, max(vsize, rsize), raw, rsize))

def disk(rva, n):
    for va, size, raw, rsize in sections:
        if va <= rva and rva + n <= va + size:
            off = rva - va
            data = exe[raw + off: raw + off + n] if off < rsize else b''
            return data + bytes(n - len(data))   # past the raw data: zero-filled .bss
    raise ValueError('rva %X is in no section' % rva)

# --- the apworld's byte builders, run with stubs for its imports (no process, no pymem) ---
src = open(os.path.join(APW, 'game_patches.py'), encoding='utf-8').read()
src = '\n'.join(l for l in src.splitlines() if not l.startswith('from .'))
mod = types.ModuleType('game_patches')
tmp = tempfile.mkdtemp()

def shuffle_dict(d):   # com_ap_methods.shuffle_dict: the values shuffled over the keys (fixed seed here)
    keys, vals = list(d.keys()), list(d.values())
    random.Random(4).shuffle(vals)
    return dict(zip(keys, vals))

mod.__dict__.update({
    'logging': __import__('logging'), 'traceback': __import__('traceback'), 'shuffle_dict': shuffle_dict,
    'pc_read_bytes': lambda pm, addr, n: disk(addr - HOST_BASE, n),
})
exec(compile(src, 'game_patches.py', 'exec'), mod.__dict__)

ctx = types.SimpleNamespace(doctor_option=1, skill_exp_multi=2, exp_multi=1, gay_dating=1, fp_multi=2,
                            extra_routine_ptr=CAVE, chest_shuffle=1, processes_base=HOST_BASE, pm=None,
                            seed_f=types.SimpleNamespace(ap_mod_path=tmp))
pm = mod.PatchManager()
pm.build_patches(ctx)
patches = []
for ps in pm.patch_sets:
    for p in ps.patches:
        patches.append((p.name, p.offset, p.instructions, p.name.startswith('Savemod')))
# switched on mid-game by client_methods.py (Pia's Secret Spring, Iris's Song, Pandora's Mandate, King's Order)
for key in ('pia', 'iris', 'pandora_fp'):
    p = mod.item_patches[key]
    patches.append((p.name, p.offset, p.instructions, False))
patches.append(('Pandora_Tame_Shift', 0x971EF, bytes([0x1F]), False))                       # client_methods.py:163
patches.append(('Kings_Order', 0x21CE92, bytes([0xE9, 0xBC, 0, 0, 0, 0x90]), False))        # client_methods.py:175
patches.append(('Menu_Slot_Row', 0x158960, b'\x42\x0f\xB6\x84\x02\x7B\x05\x00\x00', False))  # menu_slot_row_patches
shutil.rmtree(tmp, ignore_errors=True)

# patch_injects: (cave offset, builder, site rva, pad, reg)
injects = [
    (0x200, mod.airship_mod(), 0x1F464B, 2, 'rax', 'airship_mod'),
    (0x240, mod.airship_mod_2(), 0x21C656, 5, 'rax', 'airship_mod_2'),
    (0x000, mod.generate_fish(HOST_BASE), 0x180CC0, 4, 'rax', 'generate_fish'),
    (0x040, mod.aquaticus_rain(HOST_BASE), 0x185830, 1, 'rax', 'aquaticus_rain'),
    (0x080, mod.ventis_wind(HOST_BASE), 0x1711F4, 20, 'r14', 'ventis_wind'),
    (0x0C0, mod.fiersome_sun(HOST_BASE), 0x185C26, 1, 'rdx', 'fiersome_sun'),
    (0x140, mod.pandora_mandate(HOST_BASE), 0x1E3841, 3, 'rcx', 'pandora_mandate'),
    (0x280, mod.lucky_charm(HOST_BASE), 0x9676D, 2, 'rcx', 'lucky_charm'),
]

out = {'format': 1, 'seed': 'AP_48213907655120339874', 'revision': 3, 'bundlePatch1_moved': True,
       'patches': [], 'injects': []}
for name, rva, b, host_only in patches:
    e = {'name': name, 'rva': '0x%X' % rva, 'bytes': b.hex().upper(), 'original': disk(rva, len(b)).hex().upper()}
    if host_only: e['host_only'] = True
    out['patches'].append(e)
for off, code, rva, pad, reg, name in injects:
    fix = []
    for at in range(len(code) - 7):   # every 8-byte absolute address into the host's RF4S.exe
        v = struct.unpack_from('<Q', code, at)[0]
        if HOST_BASE <= v < HOST_BASE + 0x1000000:
            fix.append({'at': at, 'rva': '0x%X' % (v - HOST_BASE)})
    site = mod.generate_inject(CAVE, off, pad, reg)
    assert len(site) == (13 if reg == 'r14' else 12) + pad
    out['injects'].append({'name': name, 'rva': '0x%X' % rva, 'reg': reg, 'pad': pad,
                           'code': code.hex().upper(), 'rva_fixups': fix})
    print('%-16s site +%X %2d B, original %s, cave %d B, %d fixup(s)' % (name, rva, len(site), disk(rva, len(site)).hex().upper(), len(code), len(fix)))
with open(OUT, 'w', encoding='utf-8', newline='\n') as f:
    json.dump(out, f, indent=1)
    f.write('\n')
print('%d patches, %d injects -> %s' % (len(out['patches']), len(out['injects']), OUT))
