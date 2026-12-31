#!/usr/bin/env python3
"""Zero-missing asset audit: every referenced icon/model/texture/sound/map/cfg
must exist in the target file set (stage dir, or old stage + patch zip applied).

Usage: audit_assets.py <stage_root> [--patch <patch.zip>]... [--json out]
Exit 1 if any referenced asset is missing (gate).
"""
import os, re, sys, json, zipfile
from collections import defaultdict

EXTS = r'(?:png|jpg|jpeg|tga|dds|bmp|gif|wav|ogg|mp3|iqm|md5mesh|gltf|glb|obj|cfg|ogz|nav|efk|lua|txt|ttf|otf|frag|vert|glsl)'
PATH_RE = re.compile(r'["\']((?:packages|data)/[A-Za-z0-9_./&%+-]+\.' + EXTS + r')["\']')
# model dirs referenced without extension: ss_item_vwep/attach, mapmodel lines, mdl* in cfg
MODEL_RE = re.compile(r'(?:ss_item_vwep|ss_item_attach(?:_male)?|vwep|attach)\s+"([^"]+)"')
MAPMODEL_RE = re.compile(r'^\s*mapmodel\s+\d+\s+\d+\s+\d+\s+"([A-Za-z0-9_./-]+)"', re.M)
# texture slots in map cfg: texture <flags> "path" ; also skybox/loadsky
TEX_RE = re.compile(r'^\s*(?:texture|skybox|loadsky|cloudlayer|watercolour|fogcolour)\b[^\n"]*"([^"]+)"', re.M)
SOUND_RE = re.compile(r'^\s*(?:mapsound|sound|registersound)\b[^\n"]*"([^"]+)"', re.M)
# iqm.cfg texture lines: mdlskin/mdlalphaskin/mdlbumpmap etc "file.png" relative to model dir
MDLTEX_RE = re.compile(r'^\s*mdl\w*(?:skin|map|tex)\w*\s+(?:\S+\s+)?"?([A-Za-z0-9_./-]+\.(?:png|jpg|jpeg|tga|dds))"?', re.M)
EXEC_RE = re.compile(r'^\s*(?:exec|include)\s+"?([A-Za-z0-9_./-]+\.cfg)"?', re.M)

def fileset(root, patches):
    s = set()
    for dp, dn, fn in os.walk(root):
        dn[:] = [d for d in dn if not d.startswith('build-')]
        for f in fn:
            s.add(os.path.relpath(os.path.join(dp, f), root).replace(os.sep, '/'))
    for p in patches:
        with zipfile.ZipFile(p) as z:
            for n in z.namelist():
                if not n.endswith('/'):
                    s.add(n)
    return s

def exists(files, path):
    path = path.strip().lstrip('./')
    if path in files: return True
    # extensionless texture/sound: engine tries common exts
    if '.' not in os.path.basename(path):
        for e in ('.png','.jpg','.jpeg','.tga','.dds','.wav','.ogg','.mp3','.cfg','.ogz'):
            if path + e in files: return True
        # skybox faces: <path>_ft/_bk/_lf/_rt/_up/_dn
        if all(any(path + s + e in files for e in ('.jpg','.png','.tga')) for s in ('_ft','_bk','_lf','_rt','_up','_dn')): return True
    return False

def model_exists(files, path):
    base = 'packages/models/' + path.strip('/')
    if any(base + '/' + c in files for c in ('iqm.cfg','md5.cfg','gltf.cfg','obj.cfg','md2.cfg','md3.cfg','tris.md2','tris.md3')): return True
    # feet attaches render as <path>_l / <path>_r boot pair (items.cpp check)
    return all(any(base + s + '/' + c in files for c in ('iqm.cfg','md5.cfg','gltf.cfg','obj.cfg','md2.cfg','md3.cfg','tris.md2','tris.md3')) for s in ('_l','_r'))

def main():
    root = sys.argv[1]
    patches, jsonout, refs_root = [], None, None
    i = 2
    while i < len(sys.argv):
        if sys.argv[i] == '--patch': patches.append(sys.argv[i+1]); i += 2
        elif sys.argv[i] == '--json': jsonout = sys.argv[i+1]; i += 2
        elif sys.argv[i] == '--refs-root': refs_root = sys.argv[i+1]; i += 2
        else: i += 1
    files = fileset(root, patches)
    # reference sources are read from the stage itself (the shipped cfg/data/lua)
    refs = defaultdict(set)   # missing path -> sources
    total = 0
    scan_exts = ('.cfg', '.lua', '.txt')
    for rel in sorted(fileset(refs_root, []) if refs_root else files):
        if not rel.endswith(scan_exts): continue
        if rel.startswith(('docs/', 'resources/')): continue
        full = os.path.join(refs_root or root, rel)
        if not os.path.isfile(full): continue  # patch-only cfg: content unknown, skip scan
        try: text = open(full, encoding='utf-8', errors='ignore').read()
        except OSError: continue
        found = []
        for m in PATH_RE.finditer(text): found.append(('path', m.group(1)))
        for m in MODEL_RE.finditer(text): found.append(('model', m.group(1)))
        if rel.startswith('packages/base/'):
            for m in MAPMODEL_RE.finditer(text): found.append(('model', m.group(1)))
            for m in TEX_RE.finditer(text):
                p = m.group(1)
                if not p.startswith(('packages/', 'data/')): p = 'packages/' + p
                found.append(('path', p))
            for m in SOUND_RE.finditer(text):
                p = m.group(1)
                if not p.startswith(('packages/', 'data/')): p = 'packages/sounds/' + p
                found.append(('path', p))
        if os.path.basename(rel) in ('iqm.cfg','md5.cfg','gltf.cfg','obj.cfg'):
            d = os.path.dirname(rel)
            for m in MDLTEX_RE.finditer(text):
                p = m.group(1)
                if '/' not in p: p = d + '/' + p
                elif not p.startswith('packages/'): p = d + '/' + p
                found.append(('path', p))
        for m in EXEC_RE.finditer(text):
            p = m.group(1)
            if not p.startswith(('packages/','data/')): p = 'data/' + p
            found.append(('path', p))
        for kind, p in found:
            if '%' in p or '$' in p or '*' in p: continue
            total += 1
            ok = model_exists(files, p) if kind == 'model' else exists(files, p)
            if not ok:
                refs[(kind + ':' + p)].add(rel)
    print(f'target={root} patches={patches} files={len(files)} references={total} missing_unique={len(refs)}')
    for p in sorted(refs):
        print(f'MISSING {p}  <- {sorted(refs[p])[:3]}')
    if jsonout:
        json.dump({'references': total, 'missing': {k: sorted(v) for k, v in refs.items()}}, open(jsonout, 'w'), indent=1)
    return 1 if refs else 0

if __name__ == '__main__':
    sys.exit(main())
