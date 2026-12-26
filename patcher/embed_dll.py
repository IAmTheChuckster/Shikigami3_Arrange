"""Put release/d3d8.dll and the shim's default s3_shim.ini (DEFAULT_INI in shim_src/shim.c) into
index.html. Run after every shim rebuild."""
import base64, codecs, json, os, re
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
page = os.path.join(root, 'index.html')
html = open(page, encoding='utf-8', newline='').read()
b64 = base64.b64encode(open(os.path.join(root, 'release', 'd3d8.dll'), 'rb').read()).decode()
new, n = re.subn(r'(// DLL_B64_BEGIN\r?\nconst DLL_B64 = ")[^"]*(")', lambda m: m.group(1) + b64 + m.group(2), html)
assert n == 1, 'DLL markers not found in index.html'

# the C string literals of DEFAULT_INI, up to the ';' that ends the statement
src = open(os.path.join(root, 'shim_src', 'shim.c'), encoding='utf-8', errors='replace').read()
pos = src.index('static const char DEFAULT_INI[] =') + len('static const char DEFAULT_INI[] =')
token = re.compile(r'\s+|/\*.*?\*/|//[^\n]*|"((?:\\.|[^"\\])*)"|;', re.S)
parts = []
while True:
    m = token.match(src, pos)
    assert m, 'cannot read DEFAULT_INI'
    pos = m.end()
    if m.group() == ';':
        break
    if m.group(1) is not None:
        parts.append(codecs.decode(m.group(1), 'unicode_escape'))
ini = ''.join(parts).replace('\r\n', '\n').replace('\n', '\r\n')
new, n = re.subn(r'(// INI_BEGIN\r?\n)const INI = [^\n]*?;(\r?\n// INI_END)', lambda m: m.group(1) + 'const INI = ' + json.dumps(ini) + ';' + m.group(2), new)
assert n == 1, 'INI markers not found in index.html'
open(page, 'w', encoding='utf-8', newline='').write(new)
print('embedded', len(b64), 'base64 characters and a', len(ini), 'character ini')
