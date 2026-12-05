#!/usr/bin/env python3
"""Bend every shader with the push field from the compute stick.

nexxvis shifts the pixel coordinate that it hands to mainImage by the push
field (the three band fields, weighted by the band levels). Shaders that
read iField themselves, or carry the tag "nv:field=0", are left alone
(iFieldWarp = 0 for them). Needs patch_field.py first. Idempotent; aborts
when an anchor is missing."""
import sys
p = sys.argv[1]; s = open(p).read()
if "iFieldWarp" in s:
    print("already patched"); sys.exit(0)
def rep(a, b, n=1):
    global s
    c = s.count(a)
    assert c == n, f"anchor count {c} != {n}: {a[:60]!r}"
    s = s.replace(a, b)

rep('    "uniform float iFieldOn; /* 0..1, 0 while there is no fresh field */\\n"\n',
    '    "uniform float iFieldOn; /* 0..1, 0 while there is no fresh field */\\n"\n'
    '    "uniform float iFieldWarp; /* 1 when nexxvis bends the coordinates for this shader */\\n"\n')
rep('    "\\nvoid main(){ vec4 c = vec4(0.0); mainImage(c, gl_FragCoord.xy); nv_FragColor = vec4(c.rgb, 1.0); }\\n";',
    r'''    /* The push is 0.143 of the picture height at full field: the same
       size on screen as in 17-cymatics-stereo. The row is clamped half a
       texel inside each stacked field so the filter does not mix them. */
    "\nvoid main(){ vec4 c = vec4(0.0); vec2 nvFc = gl_FragCoord.xy;\n"
    "  float nvK = iFieldWarp * iFieldOn;\n"
    "  if (nvK > 0.0) {\n"
    "    vec2 nvS = nvFc / iResolution.xy; float nvR = float(textureSize(iField, 0).y) / 3.0;\n"
    "    float nvV = clamp(nvS.y, 0.5 / nvR, 1.0 - 0.5 / nvR) / 3.0;\n"
    "    vec3 nvW = iLevel.xyz + 0.07;\n"
    "    vec2 nvP = nvW.x * texture(iField, vec2(nvS.x, nvV)).rg\n"
    "             + nvW.y * texture(iField, vec2(nvS.x, nvV + 1.0 / 3.0)).rg\n"
    "             + nvW.z * texture(iField, vec2(nvS.x, nvV + 2.0 / 3.0)).rg;\n"
    "    nvP = (nvP / (nvW.x + nvW.y + nvW.z) * 255.0 - 128.0) / 127.0;\n"
    "    nvFc += 0.143 * nvK * nvP * iResolution.y;\n"
    "  }\n"
    "  mainImage(c, nvFc); nv_FragColor = vec4(c.rgb, 1.0); }\n";''')
rep("float scale; } Viz;", "float scale, fwarp; GLint uFieldWarp; } Viz;")
rep("        if (tag) sc = atof(tag + 9);\n",
    "        if (tag) sc = atof(tag + 9);\n"
    "        /* shaders that use the push field themselves, or opt out, are not bent by the host */\n"
    '        float fw = (strstr(body, "iField") || strstr(body, "nv:field=0")) ? 0.0f : 1.0f;\n')
rep("        v->scale = sc;\n",
    '        v->scale = sc;\n        v->fwarp = fw; v->uFieldWarp = glGetUniformLocation(p, "iFieldWarp");\n')
rep("                glUniform1f(v->uFieldOn, fld.on);\n",
    "                glUniform1f(v->uFieldOn, fld.on);\n                glUniform1f(v->uFieldWarp, v->fwarp);\n")
open(p, "w").write(s)
print("patched: host-level field bend for all shaders")
