#!/usr/bin/env python3
"""
Code generator for lar-gles-bridge: parses Android NDK GLES3/gl32.h and generates
wire-compatible client (guest glibc libGLESv2.so.2) and server (host Bionic
liblar_gles_server.so) RPC bindings for all OpenGL ES 2.0 / 3.0 / 3.1 / 3.2 core
functions plus key OES/EXT/ANGLE/KHR aliases used by Firefox WebRender & WebGL.
"""

import glob
import os
import re
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
GEN_DIR = os.path.join(SCRIPT_DIR, "gen")
os.makedirs(GEN_DIR, exist_ok=True)

# Locate NDK gl32.h (supports ANDROID_NDK_HOME / ANDROID_NDK_ROOT / ANDROID_HOME / ~/Android/Sdk)
search_roots = []
for env_var in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT"):
    val = os.environ.get(env_var)
    if val:
        search_roots.append(os.path.join(val, "toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/GLES3/gl32.h"))
for sdk_var in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
    val = os.environ.get(sdk_var)
    if val:
        search_roots.append(os.path.join(val, "ndk/*/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/GLES3/gl32.h"))
search_roots.append(os.path.expanduser("~/Android/Sdk/ndk/*/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/GLES3/gl32.h"))

ndk_candidates = []
for pat in search_roots:
    ndk_candidates.extend(sorted(glob.glob(pat)))
if not ndk_candidates:
    sys.exit("ERROR: Android NDK GLES3/gl32.h not found (set ANDROID_NDK_HOME)")
GL32_H = ndk_candidates[-1]

# Functions implemented by hand in client_gles_custom.c & server_gles_custom.c
CUSTOM_FUNCS = {
    "glShaderSource",
    "glBufferData",
    "glBufferSubData",
    "glTexImage2D",
    "glTexSubImage2D",
    "glTexImage3D",
    "glTexSubImage3D",
    "glCompressedTexImage2D",
    "glCompressedTexSubImage2D",
    "glCompressedTexImage3D",
    "glCompressedTexSubImage3D",
    "glReadPixels",
    "glGetString",
    "glGetStringi",
    "glGetIntegerv",
    "glGetInteger64v",
    "glGetFloatv",
    "glGetBooleanv",
    "glGetIntegeri_v",
    "glGetInteger64i_v",
    "glGetBooleani_v",
    "glVertexAttribPointer",
    "glVertexAttribIPointer",
    "glDrawArrays",
    "glDrawArraysInstanced",
    "glDrawElements",
    "glDrawElementsInstanced",
    "glDrawRangeElements",
    "glBindBuffer",
    "glDeleteBuffers",
    "glBindVertexArray",
    "glDeleteVertexArrays",
    "glEnableVertexAttribArray",
    "glDisableVertexAttribArray",
    "glVertexAttribDivisor",
    "glPixelStorei",
    "glBindFramebuffer",
    "glDeleteFramebuffers",
    "glDrawBuffers",
    "glReadBuffer",
    "glInvalidateFramebuffer",
    "glInvalidateSubFramebuffer",
    "glMapBufferRange",
    "glFlushMappedBufferRange",
    "glUnmapBuffer",
    "glGetShaderInfoLog",
    "glGetProgramInfoLog",
    "glGetShaderSource",
    "glGetActiveAttrib",
    "glGetActiveUniform",
    "glGetActiveUniformBlockName",
    "glGetActiveUniformBlockiv",
    "glGetUniformIndices",
    "glGetActiveUniformsiv",
    "glGetUniformfv",
    "glGetUniformiv",
    "glGetUniformuiv",
    "glTransformFeedbackVaryings",
    "glGetTransformFeedbackVarying",
    "glGetProgramBinary",
    "glProgramBinary",
    "glGetBufferParameteriv",
    "glGetBufferParameteri64v",
    "glGetInternalformativ",
    "glGetSynciv",
    "glFenceSync",
    "glDeleteSync",
    "glClientWaitSync",
    "glWaitSync",
    "glIsSync",
    "glGetShaderPrecisionFormat",
    "glGetAttachedShaders",
    "glGetVertexAttribfv",
    "glGetVertexAttribiv",
    "glGetVertexAttribIiv",
    "glGetVertexAttribIuiv",
    "glGetVertexAttribPointerv",
    # Debug callbacks / rare GLES 3.2 pointer/indirect funcs handled as safe stubs
    "glDebugMessageCallback",
    "glGetDebugMessageLog",
    "glGetPointerv",
    "glShaderBinary",
    "glGetBufferPointerv",
    "glGetObjectLabel",
    "glGetObjectPtrLabel",
    "glObjectPtrLabel",
    "glReadnPixels",
    "glGetnUniformfv",
    "glGetnUniformiv",
    "glGetnUniformuiv",
    "glDrawArraysIndirect",
    "glDrawElementsIndirect",
    "glDrawElementsBaseVertex",
    "glDrawRangeElementsBaseVertex",
    "glDrawElementsInstancedBaseVertex",
    "glGetProgramInterfaceiv",
    "glGetProgramResourceIndex",
    "glGetProgramResourceName",
    "glGetProgramResourceiv",
    "glGetProgramResourceLocation",
    "glGetFramebufferParameteriv",
    "glGetTexLevelParameterfv",
    "glGetTexLevelParameteriv",
    "glGetMultisamplefv",
    "glGetSamplerParameterIiv",
    "glGetSamplerParameterIuiv",
    "glGetTexParameterIiv",
    "glGetTexParameterIuiv",
    "glSamplerParameterIiv",
    "glSamplerParameterIuiv",
    "glTexParameterIiv",
    "glTexParameterIuiv",
    "glProgramUniform1fv",
    "glProgramUniform2fv",
    "glProgramUniform3fv",
    "glProgramUniform4fv",
    "glProgramUniform1iv",
    "glProgramUniform2iv",
    "glProgramUniform3iv",
    "glProgramUniform4iv",
    "glProgramUniform1uiv",
    "glProgramUniform2uiv",
    "glProgramUniform3uiv",
    "glProgramUniform4uiv",
    "glProgramUniformMatrix2fv",
    "glProgramUniformMatrix3fv",
    "glProgramUniformMatrix4fv",
    "glProgramUniformMatrix2x3fv",
    "glProgramUniformMatrix3x2fv",
    "glProgramUniformMatrix2x4fv",
    "glProgramUniformMatrix4x2fv",
    "glProgramUniformMatrix3x4fv",
    "glProgramUniformMatrix4x3fv",
    "glDebugMessageControl",
    "glDebugMessageInsert",
    "glPushDebugGroup",
    "glObjectLabel",
    "glCreateShaderProgramv",
    "glGetProgramPipelineInfoLog",
    "glGetProgramPipelineiv",
}

SCALAR_TYPES = {
    "GLenum", "GLboolean", "GLbitfield", "GLbyte", "GLubyte", "GLshort", "GLushort",
    "GLint", "GLuint", "GLsizei", "GLfloat", "GLintptr", "GLsizeiptr", "GLint64", "GLuint64",
    "GLfixed",
}

# Fixed element counts for vector uniform / attrib / clear / parameter functions
FIXED_VEC_COUNTS = {
    "glVertexAttrib1fv": (1, 1),
    "glVertexAttrib2fv": (1, 2),
    "glVertexAttrib3fv": (1, 3),
    "glVertexAttrib4fv": (1, 4),
    "glVertexAttribI4iv": (1, 4),
    "glVertexAttribI4uiv": (1, 4),
    "glClearBufferiv": (2, 4),
    "glClearBufferuiv": (2, 4),
    "glClearBufferfv": (2, 4),
    "glTexParameterfv": (2, 4),
    "glTexParameteriv": (2, 4),
    "glSamplerParameterfv": (2, 4),
    "glSamplerParameteriv": (2, 4),
}

# Uniform *v multipliers (elem count = count * mult)
UNIFORM_VEC_MULT = {
    "glUniform1fv": 1, "glUniform2fv": 2, "glUniform3fv": 3, "glUniform4fv": 4,
    "glUniform1iv": 1, "glUniform2iv": 2, "glUniform3iv": 3, "glUniform4iv": 4,
    "glUniform1uiv": 1, "glUniform2uiv": 2, "glUniform3uiv": 3, "glUniform4uiv": 4,
    "glUniformMatrix2fv": 4, "glUniformMatrix3fv": 9, "glUniformMatrix4fv": 16,
    "glUniformMatrix2x3fv": 6, "glUniformMatrix3x2fv": 6,
    "glUniformMatrix2x4fv": 8, "glUniformMatrix4x2fv": 8,
    "glUniformMatrix3x4fv": 12, "glUniformMatrix4x3fv": 12,
}

# Single-int/float out-parameter getters (e.g. glGetShaderiv(shader, pname, *params))
SINGLE_OUT_GETTERS = {
    "glGetShaderiv",
    "glGetProgramiv",
    "glGetFramebufferAttachmentParameteriv",
    "glGetRenderbufferParameteriv",
    "glGetQueryiv",
    "glGetQueryObjectuiv",
    "glGetTexParameterfv",
    "glGetTexParameteriv",
    "glGetSamplerParameterfv",
    "glGetSamplerParameteriv",
}

def parse_gl32_h(path):
    text = open(path).read()
    pat = re.compile(r"GL_APICALL\s+(.+?)\s+GL_APIENTRY\s+(gl\w+)\s*\(([^)]*)\)\s*;")
    funcs = []
    seen = set()
    for m in pat.finditer(text):
        ret = " ".join(m.group(1).split())
        name = m.group(2)
        if name in seen:
            continue
        seen.add(name)
        raw_params = m.group(3).strip()
        params = []
        if raw_params and raw_params != "void":
            for p in raw_params.split(","):
                p = " ".join(p.strip().split())
                # split type and param name
                pm = re.match(r"^(.*?)(\*+)\s*(\w+)$", p)
                if pm:
                    ptype = pm.group(1).strip() + " " + pm.group(2)
                    pname = pm.group(3)
                else:
                    parts = p.rsplit(" ", 1)
                    ptype, pname = parts[0].strip(), parts[1].strip()
                params.append((ptype, pname))
        funcs.append((ret, name, params))
    return funcs

def wire_c_type(t):
    if t in ("GLintptr", "GLsizeiptr", "GLint64"):
        return "int64_t"
    if t == "GLuint64":
        return "uint64_t"
    if t == "GLfloat":
        return "float"
    if t in ("GLboolean", "GLubyte"):
        return "uint8_t"
    if t == "GLbyte":
        return "int8_t"
    if t == "GLshort":
        return "int16_t"
    if t == "GLushort":
        return "uint16_t"
    if t in ("GLint", "GLsizei", "GLfixed"):
        return "int32_t"
    return "uint32_t"

def classify(ret, name, params):
    if name in CUSTOM_FUNCS:
        return ("custom", None)
    # 1. Pure scalar args
    if all(pt in SCALAR_TYPES for pt, _ in params):
        if ret == "void":
            return ("scalar_void", None)
        if ret in SCALAR_TYPES:
            return ("scalar_ret", None)
    # 2. C-string arg (const GLchar *name) + scalar args
    str_idxs = [i for i, (pt, _) in enumerate(params) if pt == "const GLchar *"]
    if len(str_idxs) == 1 and all(i == str_idxs[0] or pt in SCALAR_TYPES for i, (pt, _) in enumerate(params)):
        if ret == "void" or ret in SCALAR_TYPES:
            return ("cstr", str_idxs[0])
    # 3. glGen*(GLsizei n, GLuint *ids)
    if name.startswith("glGen") and len(params) == 2 and params[0][0] == "GLsizei" and params[1][0] == "GLuint *":
        return ("gen_ids", None)
    # 4. glDelete*(GLsizei n, const GLuint *ids)
    if name.startswith("glDelete") and len(params) == 2 and params[0][0] == "GLsizei" and params[1][0] == "const GLuint *":
        return ("delete_ids", None)
    # 5. glUniform*v / glUniformMatrix*fv
    if name in UNIFORM_VEC_MULT:
        return ("uniform_vec", UNIFORM_VEC_MULT[name])
    # 6. Fixed vector inputs (glVertexAttrib*fv, glClearBuffer*v, glTexParameter*v, glSamplerParameter*v)
    if name in FIXED_VEC_COUNTS:
        return ("fixed_vec", FIXED_VEC_COUNTS[name])
    # 7. Single-value out getters (glGetShaderiv, glGetProgramiv, etc.)
    if name in SINGLE_OUT_GETTERS:
        return ("single_out", None)
    return ("unhandled", None)

funcs = parse_gl32_h(GL32_H)
gen_funcs = []
unhandled = []

for ret, name, params in funcs:
    kind, extra = classify(ret, name, params)
    if kind == "unhandled":
        unhandled.append((ret, name, params))
    elif kind != "custom":
        gen_funcs.append((ret, name, params, kind, extra))

if unhandled:
    print("WARNING: unhandled GLES 3.2 functions:", file=sys.stderr)
    for ret, name, params in unhandled:
        print(f"  {ret} {name}({params})", file=sys.stderr)
    sys.exit(1)

print(f"[gen_gles] Parsed {len(funcs)} GLES 3.2 functions: {len(gen_funcs)} auto-generated, {len(funcs) - len(gen_funcs)} custom")

# 1. Generate gles_ops_gen.h
with open(os.path.join(GEN_DIR, "gles_ops_gen.h"), "w") as f:
    f.write("/* Auto-generated by gen_gles.py — DO NOT EDIT */\n")
    f.write("#ifndef LAR_GLES_OPS_GEN_H\n#define LAR_GLES_OPS_GEN_H\n\n")
    f.write("enum {\n")
    for idx, (_, name, _, _, _) in enumerate(gen_funcs):
        f.write(f"    LAR_OP_{name} = {200 + idx},\n")
    f.write("};\n\n#endif\n")

# 2. Generate gles_client_gen.c
with open(os.path.join(GEN_DIR, "gles_client_gen.c"), "w") as f:
    f.write("/* Auto-generated by gen_gles.py — DO NOT EDIT */\n\n")
    for ret, name, params, kind, extra in gen_funcs:
        sig = ", ".join(f"{pt} {pn}" for pt, pn in params) if params else "void"
        f.write(f"__attribute__((visibility(\"default\")))\n{ret} {name}({sig}) {{\n")
        if kind == "scalar_void":
            if params:
                f.write("    struct __attribute__((packed)) {\n")
                for pt, pn in params:
                    f.write(f"        {wire_c_type(pt)} {pn};\n")
                f.write("    } args = { " + ", ".join(f"({wire_c_type(pt)}){pn}" for pt, pn in params) + " };\n")
                if name == "glFinish":
                    f.write(f"    lar_ring_call_sync(LAR_OP_{name}, &args, sizeof(args));\n")
                elif name == "glFlush":
                    f.write(f"    lar_ring_send_async_flush(LAR_OP_{name}, &args, sizeof(args));\n")
                else:
                    f.write(f"    lar_ring_send_async(LAR_OP_{name}, &args, sizeof(args));\n")
            else:
                if name == "glFinish":
                    f.write(f"    lar_ring_call_sync(LAR_OP_{name}, NULL, 0);\n")
                elif name == "glFlush":
                    f.write(f"    lar_ring_send_async_flush(LAR_OP_{name}, NULL, 0);\n")
                else:
                    f.write(f"    lar_ring_send_async(LAR_OP_{name}, NULL, 0);\n")
        elif kind == "scalar_ret":
            if params:
                f.write("    struct __attribute__((packed)) {\n")
                for pt, pn in params:
                    f.write(f"        {wire_c_type(pt)} {pn};\n")
                f.write("    } args = { " + ", ".join(f"({wire_c_type(pt)}){pn}" for pt, pn in params) + " };\n")
                f.write(f"    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_{name}, &args, sizeof(args));\n")
            else:
                f.write(f"    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_{name}, NULL, 0);\n")
            f.write(f"    return shm ? ({ret})shm->reply_u64 : ({ret})0;\n")
        elif kind == "cstr":
            sidx = extra
            sname = params[sidx][1]
            scalar_params = [(pt, pn) for i, (pt, pn) in enumerate(params) if i != sidx]
            f.write(f"    uint32_t slen = {sname} ? (uint32_t)strlen({sname}) + 1u : 0u;\n")
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("        uint32_t slen;\n")
            f.write("    } hdr = { " + ", ".join([f"({wire_c_type(pt)}){pn}" for pt, pn in scalar_params] + ["slen"]) + " };\n")
            if ret == "void":
                f.write(f"    lar_ring_send_async2(LAR_OP_{name}, &hdr, sizeof(hdr), {sname}, slen);\n")
            else:
                f.write(f"    lar_gles_shm_t *shm = lar_ring_call_sync2(LAR_OP_{name}, &hdr, sizeof(hdr), {sname}, slen);\n")
                f.write(f"    return shm ? ({ret})shm->reply_u64 : ({ret})-1;\n")
        elif kind == "gen_ids":
            n_arg, ptr_arg = params[0][1], params[1][1]
            f.write(f"    if ({n_arg} <= 0 || !{ptr_arg}) return;\n")
            f.write(f"    int32_t cnt = {n_arg};\n")
            f.write(f"    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_{name}, &cnt, sizeof(cnt));\n")
            f.write(f"    if (shm && shm->reply_len >= (uint32_t)cnt * 4u) memcpy({ptr_arg}, shm->reply_data, (size_t)cnt * 4u);\n")
        elif kind == "delete_ids":
            n_arg, ptr_arg = params[0][1], params[1][1]
            f.write(f"    if ({n_arg} <= 0 || !{ptr_arg}) return;\n")
            f.write(f"    int32_t cnt = {n_arg};\n")
            f.write(f"    lar_ring_send_async2(LAR_OP_{name}, &cnt, sizeof(cnt), {ptr_arg}, (uint32_t)cnt * 4u);\n")
        elif kind == "uniform_vec":
            mult = extra
            # last param is pointer, second param is count
            ptr_t, ptr_n = params[-1]
            base_t = ptr_t.replace("const ", "").replace("*", "").strip()
            elem_sz = 4
            scalar_params = params[:-1]
            cnt_n = params[1][1]
            f.write(f"    if ({cnt_n} <= 0 || !{ptr_n}) return;\n")
            f.write(f"    uint32_t bytes = (uint32_t){cnt_n} * {mult * elem_sz}u;\n")
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("    } hdr = { " + ", ".join(f"({wire_c_type(pt)}){pn}" for pt, pn in scalar_params) + " };\n")
            f.write(f"    lar_ring_send_async2(LAR_OP_{name}, &hdr, sizeof(hdr), {ptr_n}, bytes);\n")
        elif kind == "fixed_vec":
            pidx, nelems = extra
            ptr_t, ptr_n = params[pidx]
            scalar_params = [p for i, p in enumerate(params) if i != pidx]
            f.write(f"    if (!{ptr_n}) return;\n")
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("    } hdr = { " + ", ".join(f"({wire_c_type(pt)}){pn}" for pt, pn in scalar_params) + " };\n")
            f.write(f"    lar_ring_send_async2(LAR_OP_{name}, &hdr, sizeof(hdr), {ptr_n}, {nelems * 4}u);\n")
        elif kind == "single_out":
            ptr_t, ptr_n = params[-1]
            scalar_params = params[:-1]
            f.write(f"    if (!{ptr_n}) return;\n")
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("    } args = { " + ", ".join(f"({wire_c_type(pt)}){pn}" for pt, pn in scalar_params) + " };\n")
            f.write(f"    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_{name}, &args, sizeof(args));\n")
            f.write(f"    if (shm && shm->reply_len >= 4u) memcpy({ptr_n}, shm->reply_data, shm->reply_len <= 16u ? shm->reply_len : 4u);\n")
        f.write("}\n\n")

    # Lookup table for eglGetProcAddress covering ALL generated + custom + extension functions
    f.write("typedef struct { const char *name; void *fn; } lar_proc_entry_t;\n")
    f.write("static const lar_proc_entry_t g_lar_gen_procs[] = {\n")
    for _, name, _, _, _ in gen_funcs:
        f.write(f'    {{ "{name}", (void *){name} }},\n')
    f.write("    { NULL, NULL }\n};\n")

# 3. Generate gles_server_gen.c (switch body included by server_main.c)
with open(os.path.join(GEN_DIR, "gles_server_gen.c"), "w") as f:
    f.write("/* Auto-generated by gen_gles.py — DO NOT EDIT */\n\n")
    for ret, name, params, kind, extra in gen_funcs:
        f.write(f"case LAR_OP_{name}: {{\n")
        if kind == "scalar_void":
            if params:
                f.write("    struct __attribute__((packed)) {\n")
                for pt, pn in params:
                    f.write(f"        {wire_c_type(pt)} {pn};\n")
                f.write("    } a;\n")
                f.write("    if (plen < sizeof(a)) break;\n")
                f.write("    memcpy(&a, payload, sizeof(a));\n")
                call_args = ", ".join(f"({pt})a.{pn}" for pt, pn in params)
                f.write(f"    {name}({call_args});\n")
            else:
                f.write(f"    {name}();\n")
            if name == "glFinish":
                f.write("    lar_reply_ok(shm, reply_fd, 0, 0);\n")
        elif kind == "scalar_ret":
            if params:
                f.write("    struct __attribute__((packed)) {\n")
                for pt, pn in params:
                    f.write(f"        {wire_c_type(pt)} {pn};\n")
                f.write("    } a;\n")
                f.write("    if (plen < sizeof(a)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }\n")
                f.write("    memcpy(&a, payload, sizeof(a));\n")
                call_args = ", ".join(f"({pt})a.{pn}" for pt, pn in params)
                f.write(f"    {ret} r = {name}({call_args});\n")
            else:
                f.write(f"    {ret} r = {name}();\n")
            f.write("    lar_reply_ok(shm, reply_fd, (uint64_t)(int64_t)r, 0);\n")
        elif kind == "cstr":
            sidx = extra
            scalar_params = [(pt, pn) for i, (pt, pn) in enumerate(params) if i != sidx]
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("        uint32_t slen;\n")
            f.write("    } a;\n")
            f.write("    if (plen < sizeof(a)) break;\n")
            f.write("    memcpy(&a, payload, sizeof(a));\n")
            f.write("    const GLchar *cstr = (a.slen > 0 && sizeof(a) + a.slen <= plen) ? (const GLchar *)(payload + sizeof(a)) : \"\";\n")
            call_args = []
            for i, (pt, pn) in enumerate(params):
                if i == sidx:
                    call_args.append("cstr")
                else:
                    call_args.append(f"({pt})a.{pn}")
            if ret == "void":
                f.write(f"    {name}({', '.join(call_args)});\n")
            else:
                f.write(f"    {ret} r = {name}({', '.join(call_args)});\n")
                f.write("    lar_reply_ok(shm, reply_fd, (uint64_t)(int64_t)r, 0);\n")
        elif kind == "gen_ids":
            f.write("    int32_t cnt = 0;\n")
            f.write("    if (plen >= 4) memcpy(&cnt, payload, 4);\n")
            f.write("    if (cnt < 0) cnt = 0;\n")
            f.write("    if ((uint32_t)cnt * 4u > LAR_GLES_REPLY_BUF_SIZE) cnt = LAR_GLES_REPLY_BUF_SIZE / 4;\n")
            f.write(f"    {name}((GLsizei)cnt, (GLuint *)shm->reply_data);\n")
            f.write("    lar_reply_ok(shm, reply_fd, 0, (uint32_t)cnt * 4u);\n")
        elif kind == "delete_ids":
            f.write("    int32_t cnt = 0;\n")
            f.write("    if (plen >= 4) memcpy(&cnt, payload, 4);\n")
            f.write("    if (cnt > 0 && 4u + (uint32_t)cnt * 4u <= plen)\n")
            f.write(f"        {name}((GLsizei)cnt, (const GLuint *)(payload + 4));\n")
        elif kind == "uniform_vec":
            ptr_t, _ = params[-1]
            scalar_params = params[:-1]
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("    } a;\n")
            f.write("    if (plen < sizeof(a)) break;\n")
            f.write("    memcpy(&a, payload, sizeof(a));\n")
            call_args = [f"({pt})a.{pn}" for pt, pn in scalar_params] + [f"({ptr_t})(payload + sizeof(a))"]
            f.write(f"    {name}({', '.join(call_args)});\n")
        elif kind == "fixed_vec":
            pidx, nelems = extra
            ptr_t, _ = params[pidx]
            scalar_params = [p for i, p in enumerate(params) if i != pidx]
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("    } a;\n")
            f.write(f"    if (plen < sizeof(a) + {nelems * 4}u) break;\n")
            f.write("    memcpy(&a, payload, sizeof(a));\n")
            call_args = []
            for i, (pt, pn) in enumerate(params):
                if i == pidx:
                    call_args.append(f"({ptr_t})(payload + sizeof(a))")
                else:
                    call_args.append(f"({pt})a.{pn}")
            f.write(f"    {name}({', '.join(call_args)});\n")
        elif kind == "single_out":
            ptr_t, _ = params[-1]
            scalar_params = params[:-1]
            f.write("    struct __attribute__((packed)) {\n")
            for pt, pn in scalar_params:
                f.write(f"        {wire_c_type(pt)} {pn};\n")
            f.write("    } a;\n")
            f.write("    if (plen < sizeof(a)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }\n")
            f.write("    memcpy(&a, payload, sizeof(a));\n")
            f.write("    memset(shm->reply_data, 0, 16);\n")
            call_args = [f"({pt})a.{pn}" for pt, pn in scalar_params] + [f"({ptr_t})shm->reply_data"]
            f.write(f"    {name}({', '.join(call_args)});\n")
            f.write("    lar_reply_ok(shm, reply_fd, 0, 4u);\n")
        f.write("    break;\n}\n")
