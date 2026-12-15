#!/usr/bin/env python3
"""Build jp_units.json (translation unit -> function names) from a decomp config dir (splits.txt + symbols.txt).
usage: units.py <decomp config dir> <out.json>"""
import sys, os, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import splits, symbols
def build(cfg, out):
  units = splits.load(os.path.join(cfg, 'splits.txt'))
  funcs = [s for s in symbols.load(os.path.join(cfg, 'symbols.txt')) if s.get('type') == 'function']
  res = {}
  for uname, secs in units:
      rng = [secs[k] for k in ('.init', '.text') if k in secs]
      names = [f['name'] for f in funcs if any(lo <= f['addr'] < hi for lo, hi in rng)]
      if names: res[uname] = names
  json.dump(res, open(out, 'w'), indent=0)
  print(len(res), 'units,', sum(len(v) for v in res.values()), 'functions')

if __name__ == '__main__':
  build(*sys.argv[1:3])
