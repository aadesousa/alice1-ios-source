#!/usr/bin/env python3
# Makes port/games/alice1/gl_table.inc: every OpenGL 1.1 function with the number of 32-bit words its arguments
# take on the stack (a double takes two), read from Mesa's GL/gl.h. Only names and sizes: facts of the API.
#   gen_gl_table.py /usr/include/GL/gl.h > gl_table.inc
import re, sys
text = open(sys.argv[1]).read()
text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
out = {}
for m in re.finditer(r'GLAPI\s+[\w\s\*]+?GLAPIENTRY\s+(gl\w+)\s*\(([^;]*?)\)\s*;', text):
    name, args = m.group(1), m.group(2).strip()
    words = 0
    if args != 'void':
        for a in args.split(','):
            words += 2 if re.search(r'\b(GLdouble|GLclampd)\b', a) and '*' not in a else 1
    out[name] = words
out.update({'glActiveTextureARB': 1, 'glClientActiveTextureARB': 1, 'glMultiTexCoord2fARB': 3, 'glLockArraysEXT': 2,
            'glUnlockArraysEXT': 0})
for name in sorted(out):
    print('GLFN(%s, %d)' % (name, out[name]))
