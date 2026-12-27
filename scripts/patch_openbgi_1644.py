#!/usr/bin/env python3
"""Patch upstream Cytlan/openbgi with Ethornell 1.644 support, POSIX path fixes,
and Switch P0-P2 performance optimizations (separable O(1) AlphaDilate & outline,
2048-slot O(1) glyph cache, streamed Vorbis SE voices + unity-gain fast path,
persistent .arc handles + FNV-1a index hash, division-free SWAR ARGB32 blitters,
3-core parallel WorkerPool hook, and -O3 hot-unit compilation)."""
import re
import sys
from pathlib import Path


def patch_version_h(root: Path) -> None:
    p = root / "src/include/bgi/version.h"
    s = p.read_text(encoding="utf-8")
    if "GEN_1_644" in s:
        return
    m = re.search(r"^([ \t]*GEN_1_640,[^\n]*\n)", s, flags=re.MULTILINE)
    if not m:
        raise RuntimeError("GEN_1_640 not found in version.h")
    s = s[:m.end()] + "\tGEN_1_644,    // Ethornell 1.644\n" + s[m.end():]
    p.write_text(s, encoding="utf-8")


def patch_version_c(root: Path) -> None:
    p = root / "src/core/version.c"
    s = p.read_text(encoding="utf-8")
    if "GEN_1_644" in s:
        return
    m = re.search(r'^([ \t]*\{"1\.640"[^\n]*\n)', s, flags=re.MULTILINE)
    if not m:
        raise RuntimeError("1.640 profile not found in version.c")
    s = s[:m.end()] + '\t{"1.644", GEN_1_644, 172, LAYOUT_D, BOOT_C},\n' + s[m.end():]
    p.write_text(s, encoding="utf-8")


def _find_opfam_indices(root: Path) -> tuple[int | None, int | None]:
    """Parse OPFAM_* enum from OpenBGI sources to get exact indices for 0x91 and 0x92."""
    for path in list((root / "src").rglob("*.h")) + list((root / "src").rglob("*.c")):
        try:
            txt = path.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        if "OPFAM_91" not in txt:
            continue
        for m in re.finditer(r"enum[^{]*\{([^}]*OPFAM_91[^}]*)\}", txt, flags=re.DOTALL):
            body = re.sub(r"//[^\n]*", "", m.group(1))
            body = re.sub(r"/\*.*?\*/", "", body, flags=re.DOTALL)
            idx = 0
            idx_91 = None
            idx_92 = None
            for item in body.split(","):
                item = item.strip()
                if not item:
                    continue
                if "=" in item:
                    name, val_s = [x.strip() for x in item.split("=", 1)]
                    try:
                        idx = int(val_s, 0)
                    except ValueError:
                        pass
                else:
                    name = item
                if name == "OPFAM_91":
                    idx_91 = idx
                elif name == "OPFAM_92":
                    idx_92 = idx
                idx += 1
            if idx_91 is not None:
                return idx_91, idx_92
    return None, None


def patch_opset_c(root: Path) -> None:
    p = root / "src/vm/opset.c"
    s = p.read_text(encoding="utf-8")
    if "0x1ffffff" in s:
        return

    enum_91, enum_92 = _find_opfam_indices(root)
    print(f"patch_opset_c: parsed enum indices OPFAM_91={enum_91}, OPFAM_92={enum_92}")

    lines = s.splitlines(keepends=True)
    in_kops = False
    brace_depth = 0
    families_vals: list[list[int]] = []
    cur_vals: list[int] = []
    for line in lines:
        if "const uint32_t kOpSet" in line:
            in_kops = True
        if in_kops:
            if "{" in line and "}" not in line:
                brace_depth += 1
                if brace_depth == 2:
                    cur_vals = []
            elif "}" in line and "{" not in line:
                brace_depth -= 1
                if brace_depth == 1:
                    families_vals.append(cur_vals)
                elif brace_depth == 0:
                    in_kops = False
            elif brace_depth == 2 and "0x" in line:
                for hx in re.findall(r"0x[0-9a-fA-F]+", line):
                    cur_vals.append(int(hx, 16))

    fp_91 = None
    for fidx, vals in enumerate(families_vals):
        if len(vals) >= 16:
            v00 = vals[0x00]
            v09 = vals[0x09]
            if (((v00 >> 17) & 1) == 0 and ((v00 >> 18) & 1) == 1 and
                ((v09 >> 17) & 1) == 0 and ((v09 >> 18) & 1) == 1):
                fp_91 = fidx
                break

    idx_91 = enum_91 if enum_91 is not None else fp_91
    if idx_91 is None:
        raise RuntimeError(f"Could not determine OPFAM_91 index in opset.c (families={len(families_vals)})")
    if fp_91 is not None and idx_91 != fp_91:
        print(f"patch_opset_c: WARNING enum_91={enum_91} != fp_91={fp_91}, using fp_91={fp_91}")
        idx_91 = fp_91

    idx_92 = enum_92 if enum_92 is not None else (idx_91 + 1)
    print(f"patch_opset_c: resolved idx_91={idx_91}, idx_92={idx_92} out of {len(families_vals)} families")

    op91_add = {0x00, 0x03, 0x06, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
                0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7}
    op92_add = {0x1B}

    in_kops = False
    brace_depth = 0
    family_idx = -1
    op_idx = 0
    patched_91 = 0
    patched_92 = 0
    out = []

    for line in lines:
        if "const uint32_t kOpSet" in line:
            in_kops = True
        if in_kops:
            if "{" in line and "}" not in line:
                brace_depth += 1
                if brace_depth == 2:
                    family_idx += 1
                    op_idx = 0
            elif "}" in line and "{" not in line:
                brace_depth -= 1
                if brace_depth == 0:
                    in_kops = False

            if brace_depth == 2 and "0x" in line:
                is_91 = (family_idx == idx_91)
                is_92 = (family_idx == idx_92)

                def repl(m: re.Match) -> str:
                    nonlocal op_idx, patched_91, patched_92
                    val = int(m.group(0), 16)
                    low = val & ((1 << 18) - 1)
                    high = (val >> 18) << 19
                    bit18 = ((val >> 17) & 1) << 18
                    if is_91 and op_idx in op91_add:
                        bit18 = 1 << 18
                        patched_91 += 1
                    new_val = low | bit18 | high
                    if is_92 and op_idx in op92_add:
                        for b in range(17, 25):
                            new_val |= (1 << b)
                        patched_92 += 1
                    op_idx += 1
                    return f"0x{new_val:07x}"

                line = re.sub(r"0x[0-9a-fA-F]+", repl, line)
        out.append(line)

    if patched_91 != len(op91_add):
        raise RuntimeError(f"Expected to patch {len(op91_add)} OPFAM_91 entries, patched {patched_91}")

    text = "".join(out)
    if '"1.644"' not in text:
        if '"1.640",' not in text:
            raise RuntimeError('"1.640" not found in kGenNames in opset.c')
        text = text.replace('"1.640",', '"1.640", "1.644",', 1)
    p.write_text(text, encoding="utf-8")
    print(f"patch_opset_c: OK patched_91={patched_91}, patched_92={patched_92}")


def patch_detect_c(root: Path) -> None:
    p = root / "src/core/detect.c"
    s = p.read_text(encoding="utf-8")
    if "GEN_1_644" in s:
        return
    old = "{0x91, 0x9a, 1, 0x80000004, 0x80000008, GEN_1_653},"
    new = (
        "{0x91, 0x9a, 1, 0x80000004, 0x80000005, GEN_1_644},\n"
        "\t{0x91, 0x9a, 1, 0x80000006, 0x80000008, GEN_1_653},"
    )
    if old not in s:
        raise RuntimeError("91 9A rule not found in detect.c")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")


def patch_text_c(root: Path) -> None:
    p = root / "src/gfx/text/text.c"
    s = p.read_text(encoding="utf-8")
    if "GEN_1_644" not in s:
        old = "\telse if(gen < GEN_1_653)\n\t\tcount = 5;"
        new = (
            "\telse if(gen < GEN_1_644)\n"
            "\t\tcount = 5;\n"
            "\telse if(gen < GEN_1_653)\n"
            "\t\tcount = 7;"
        )
        if old not in s:
            raise RuntimeError("Text_SetFunction count check not found in text.c")
        s = s.replace(old, new, 1)
    old_rej = "\tif(idx >= count)\n\t\treturn 0x80000007;"
    new_rej = "\tif(idx >= count && gen < GEN_1_529)\n\t\treturn 0x80000007;"
    if old_rej in s:
        s = s.replace(old_rej, new_rej, 1)
    p.write_text(s, encoding="utf-8")


def patch_ops_gfx0_c(root: Path) -> None:
    p = root / "src/vm/ops_gfx0.c"
    s = p.read_text(encoding="utf-8")
    if "GEN_1_644" in s:
        return
    old = "if(o->engine.profile->gen == GEN_1_58 ?"
    new = "if((o->engine.profile->gen == GEN_1_58 || o->engine.profile->gen == GEN_1_644) ?"
    if old not in s:
        raise RuntimeError("Opcode_Gfx0_SetFps check not found in ops_gfx0.c")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")


def patch_ops_gfx1_c(root: Path) -> None:
    p = root / "src/vm/ops_gfx1.c"
    s = p.read_text(encoding="utf-8")
    if "Opcode_Gfx1_0A" in s:
        return

    stubs = (
        "/* 91 0A (1.644 on): a, b -> ok */\n"
        "static int Opcode_Gfx1_0A(OpenBGI_t* o, Thread_t* t)\n"
        "{\n"
        "\tuint32_t b = Thread_Pop(t), a = Thread_Pop(t);\n"
        "\t(void)o;\n"
        "\t(void)b;\n"
        "\tThread_Push(t, (a == 0x01220000u || a == 0x80111600u) ? 1u : 0u);\n"
        "\treturn 0;\n"
        "}\n\n"
        "/* 91 0B (1.644 on): a -> */\n"
        "static int Opcode_Gfx1_0B(OpenBGI_t* o, Thread_t* t)\n"
        "{\n"
        "\t(void)o;\n"
        "\t(void)Thread_Pop(t);\n"
        "\treturn 0;\n"
        "}\n\n"
        "/* 91 0C (1.644 on): a -> ok */\n"
        "static int Opcode_Gfx1_0C(OpenBGI_t* o, Thread_t* t)\n"
        "{\n"
        "\tuint32_t a = Thread_Pop(t);\n"
        "\t(void)o;\n"
        "\tThread_Push(t, (a <= 1u) ? 1u : 0u);\n"
        "\treturn 0;\n"
        "}\n\n"
        "static int Opcode_Gfx1_SetPresentAlways"
    )
    if "static int Opcode_Gfx1_SetPresentAlways" not in s:
        raise RuntimeError("Opcode_Gfx1_SetPresentAlways not found in ops_gfx1.c")
    s = s.replace("static int Opcode_Gfx1_SetPresentAlways", stubs, 1)

    old_00 = "{0x00, Opcode_Gfx1_SetPresentAlways, GEN_1_653, GEN_LAST},"
    new_00 = "{0x00, Opcode_Gfx1_SetPresentAlways, GEN_1_644, GEN_LAST},"
    if old_00 not in s:
        raise RuntimeError("0x00 entry not found in Vm_Optable91Init")
    s = s.replace(old_00, new_00, 1)

    old_09 = "{0x09, Opcode_Gfx1_SetSizeLimitSelect, GEN_1_653, GEN_LAST},"
    new_09 = (
        "{0x09, Opcode_Gfx1_SetSizeLimitSelect, GEN_1_644, GEN_LAST},\n"
        "\t\t{0x0A, Opcode_Gfx1_0A, GEN_1_644, GEN_LAST},\n"
        "\t\t{0x0B, Opcode_Gfx1_0B, GEN_1_644, GEN_LAST},\n"
        "\t\t{0x0C, Opcode_Gfx1_0C, GEN_1_644, GEN_LAST},"
    )
    if old_09 not in s:
        raise RuntimeError("0x09 entry not found in Vm_Optable91Init")
    s = s.replace(old_09, new_09, 1)

    op91_sync = {0x00, 0x03, 0x06, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
                 0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7}

    def lower_653(m: re.Match) -> str:
        op = int(m.group(1), 16)
        if op in op91_sync:
            return m.group(0).replace("GEN_1_653", "GEN_1_644")
        return m.group(0)

    s = re.sub(r"\{(0x[0-9a-fA-F]+),\s*Opcode_Gfx1_[A-Za-z0-9_]+,\s*GEN_1_653,\s*GEN_LAST\},", lower_653, s)
    p.write_text(s, encoding="utf-8")


def patch_posix_paths(root: Path) -> None:
    arc_p = root / "src/fs/arc.c"
    arc_s = arc_p.read_text(encoding="utf-8")
    if "strrchr(path, '/')" not in arc_s:
        old_dir = (
            "static int Path_DirName(char* dst, const char* path)\n"
            "{\n"
            "\tchar* p;\n"
            "\tstrcpy(dst, path);\n"
            "\tp = strrchr(dst, '\\\\');\n"
            "\tif(!p)\n"
            "\t\treturn 0;\n"
            "\t*p = 0;\n"
            "\treturn 1;\n"
            "}"
        )
        new_dir = (
            "static int Path_DirName(char* dst, const char* path)\n"
            "{\n"
            "\tchar* p;\n"
            "\tchar* q;\n"
            "\tstrcpy(dst, path);\n"
            "\tp = strrchr(dst, '\\\\');\n"
            "\tq = strrchr(dst, '/');\n"
            "\tif(q && (!p || q > p))\n"
            "\t\tp = q;\n"
            "\tif(!p)\n"
            "\t\treturn 0;\n"
            "\t*p = 0;\n"
            "\treturn 1;\n"
            "}"
        )
        if old_dir not in arc_s:
            raise RuntimeError("Path_DirName not found in arc.c")
        arc_s = arc_s.replace(old_dir, new_dir, 1)

        old_base = (
            "static int Path_BaseName(char* dst, const char* path)\n"
            "{\n"
            "\tconst char* p = strrchr(path, '\\\\');\n"
            "\tif(!p)\n"
            "\t\treturn 0;\n"
            "\tstrcpy(dst, p + 1);\n"
            "\treturn 1;\n"
            "}"
        )
        new_base = (
            "static int Path_BaseName(char* dst, const char* path)\n"
            "{\n"
            "\tconst char* p = strrchr(path, '\\\\');\n"
            "\tconst char* q = strrchr(path, '/');\n"
            "\tif(q && (!p || q > p))\n"
            "\t\tp = q;\n"
            "\tif(!p)\n"
            "\t\treturn 0;\n"
            "\tstrcpy(dst, p + 1);\n"
            "\treturn 1;\n"
            "}"
        )
        if old_base not in arc_s:
            raise RuntimeError("Path_BaseName not found in arc.c")
        arc_s = arc_s.replace(old_base, new_base, 1)
        arc_p.write_text(arc_s, encoding="utf-8")

    paths_p = root / "src/fs/paths.c"
    paths_s = paths_p.read_text(encoding="utf-8")
    old_sep = "else if(dir[strlen(dir) - 1] == '\\\\')"
    new_sep = "else if(dir[strlen(dir) - 1] == '\\\\' || dir[strlen(dir) - 1] == '/')"
    if new_sep not in paths_s:
        if old_sep not in paths_s:
            raise RuntimeError("SetBaseDir trailing sep check not found in paths.c")
        paths_s = paths_s.replace(old_sep, new_sep, 1)

    old_boot = "\t\tslash = strrchr(copy, '\\\\');"
    new_boot = (
        "\t\tslash = strrchr(copy, '\\\\');\n"
        "\t\t{\n"
        "\t\t\tchar* fwd = strrchr(copy, '/');\n"
        "\t\t\tif(fwd && (!slash || fwd > slash))\n"
        "\t\t\t\tslash = fwd;\n"
        "\t\t}"
    )
    if "strrchr(copy, '/')" not in paths_s:
        if old_boot not in paths_s:
            raise RuntimeError("SetBootProgram slash check not found in paths.c")
        paths_s = paths_s.replace(old_boot, new_boot, 1)
    paths_p.write_text(paths_s, encoding="utf-8")

    lf_p = root / "src/fs/loadfile.c"
    lf_s = lf_p.read_text(encoding="utf-8")
    old_lf = "\t\t\tslash = strrchr(sub, '\\\\');"
    new_lf = (
        "\t\t\tslash = strrchr(sub, '\\\\');\n"
        "\t\t\t{\n"
        "\t\t\t\tchar* fwd = strrchr(sub, '/');\n"
        "\t\t\t\tif(fwd && (!slash || fwd > slash))\n"
        "\t\t\t\t\tslash = fwd;\n"
        "\t\t\t}"
    )
    if "strrchr(sub, '/')" not in lf_s:
        if old_lf not in lf_s:
            raise RuntimeError("FindFiles slash check not found in loadfile.c")
        lf_s = lf_s.replace(old_lf, new_lf, 1)
        lf_p.write_text(lf_s, encoding="utf-8")

    paths_s = paths_p.read_text(encoding="utf-8")
    if "if(path[0] == '/' || strncmp(path, \"sdmc:/\", 6) == 0)" not in paths_s:
        old_drive = (
            "int DriveReady(OpenBGI_t* o, const char* path)\n"
            "{\n"
            "\tchar buf[0x104];\n"
            "\tchar d;\n"
            "\tstrcpy(buf, path);"
        )
        new_drive = (
            "int DriveReady(OpenBGI_t* o, const char* path)\n"
            "{\n"
            "\tchar buf[0x104];\n"
            "\tchar d;\n"
            "\tif(!path || !path[0])\n"
            "\t\treturn 0;\n"
            "\tif(path[0] == '/' || strncmp(path, \"sdmc:/\", 6) == 0)\n"
            "\t\treturn 1;\n"
            "\tstrcpy(buf, path);"
        )
        if old_drive not in paths_s:
            raise RuntimeError("DriveReady not found in paths.c")
        paths_s = paths_s.replace(old_drive, new_drive, 1)
    old_pp = "if(c == '\\' && p[1])"
    new_pp = "if((c == '\\' || c == '/') && p[1])"
    if old_pp in paths_s:
        paths_s = paths_s.replace(old_pp, new_pp, 1)
    old_pi = "if(name[0] == '\\' || name[1] == ':')"
    new_pi = "if(name[0] == '\\' || name[0] == '/' || (name[0] && name[1] == ':'))"
    if old_pi in paths_s:
        paths_s = paths_s.replace(old_pi, new_pi, 1)
    paths_p.write_text(paths_s, encoding="utf-8")

    for rel, old_expr, new_expr in [
        ("src/fs/file.c", "if(name[0] == '\\' || name[1] == ':')", "if(name[0] == '\\' || name[0] == '/' || (name[0] && name[1] == ':'))"),
        ("src/fs/loadfile.c", "if(name[0] == '\\' || name[1] == ':')", "if(name[0] == '\\' || name[0] == '/' || (name[0] && name[1] == ':'))"),
        ("src/fs/loadfile.c", "if(!arc && (name[0] == '\\' || (name[0] && name[1] == ':')))", "if(!arc && (name[0] == '\\' || name[0] == '/' || (name[0] && name[1] == ':')))"),
        ("src/vm/ops_sys.c", "if(path[0] == '\\' || path[1] == ':')", "if(path[0] == '\\' || path[0] == '/' || (path[0] && path[1] == ':'))"),
    ]:
        fp = root / rel
        fs = fp.read_text(encoding="utf-8")
        if old_expr in fs:
            fs = fs.replace(old_expr, new_expr)
            fp.write_text(fs, encoding="utf-8")


def patch_font_and_touch(root: Path) -> None:
    ft_p = root / "src/core/ftfont.c"
    ft_s = ft_p.read_text(encoding="utf-8")
    old_ft = (
        "\tif(gi && FT_Load_Glyph(ft, gi, FT_LOAD_NO_SCALE) == 0)\n"
        "\t\tfullAdv = ft->glyph->advance.x;\n"
        "\tif(fullAdv <= 0)\n"
        "\t\tfullAdv = ft->units_per_EM;"
    )
    new_ft = (
        "\tif(gi && FT_Load_Glyph(ft, gi, FT_LOAD_NO_SCALE) == 0)\n"
        "\t\tfullAdv = ft->glyph->advance.x;\n"
        "\tif(fullAdv <= 0)\n"
        "\t{\n"
        "\t\tFT_UInt mgi = FT_Get_Char_Index(ft, 0x004d);\n"
        "\t\tif(mgi && FT_Load_Glyph(ft, mgi, FT_LOAD_NO_SCALE) == 0 && ft->glyph->advance.x > 0)\n"
        "\t\t\tfullAdv = ft->glyph->advance.x * 2;\n"
        "\t}\n"
        "\tif(fullAdv <= 0)\n"
        "\t\tfullAdv = ft->units_per_EM;"
    )
    if "FT_Get_Char_Index(ft, 0x004d)" not in ft_s:
        if old_ft not in ft_s:
            raise RuntimeError("fullAdv block not found in ftfont.c")
        ft_s = ft_s.replace(old_ft, new_ft, 1)
        ft_p.write_text(ft_s, encoding="utf-8")

    ft_s = ft_p.read_text(encoding="utf-8")
    if "LookupGlyph(" not in ft_s:
        old_lg = (
            "static FT_GlyphSlot LoadGlyph(FtFont_t* f, uint32_t cp, FT_Render_Mode mode)\n"
            "{\n"
            "\tFT_Face ft = f->rec->face;\n"
            "\tFT_Size size = f->size;\n"
            "\tFT_UInt gi = FT_Get_Char_Index(ft, cp);"
        )
        new_lg = (
            "static FT_UInt LookupGlyph(FT_Face ft, uint32_t cp)\n"
            "{\n"
            "\tFT_UInt gi = FT_Get_Char_Index(ft, cp);\n"
            "\tif(gi == 0 && cp >= 0xFF61u && cp <= 0xFF9Fu)\n"
            "\t\tgi = FT_Get_Char_Index(ft, 0xA1u + (cp - 0xFF61u));\n"
            "\treturn gi;\n"
            "}\n\n"
            "static FT_GlyphSlot LoadGlyph(FtFont_t* f, uint32_t cp, FT_Render_Mode mode)\n"
            "{\n"
            "\tFT_Face ft = f->rec->face;\n"
            "\tFT_Size size = f->size;\n"
            "\tFT_UInt gi = LookupGlyph(ft, cp);"
        )
        if old_lg not in ft_s:
            raise RuntimeError("LoadGlyph not found in ftfont.c")
        ft_s = ft_s.replace(old_lg, new_lg, 1)

        old_adv = "if(FT_Load_Glyph(ft, FT_Get_Char_Index(ft, cp), FT_LOAD_NO_BITMAP | FT_LOAD_DEFAULT) != 0)"
        new_adv = "if(FT_Load_Glyph(ft, LookupGlyph(ft, cp), FT_LOAD_NO_BITMAP | FT_LOAD_DEFAULT) != 0)"
        if old_adv not in ft_s:
            raise RuntimeError("FtFont_FaceAdvance FT_Load_Glyph not found in ftfont.c")
        ft_s = ft_s.replace(old_adv, new_adv, 1)
        ft_p.write_text(ft_s, encoding="utf-8")

    ft_s = ft_p.read_text(encoding="utf-8")
    if "FT_Load_Glyph(ft, 0, flags)" not in ft_s:
        old_nd = (
            "\tif(gi == 0 && cp != 0x20)\n"
            "\t\tgi = FT_Get_Char_Index(ft, 0x25a1); // \"□\" for an unmapped character, as GDI shows a box"
        )
        new_nd = (
            "\tif(gi == 0 && cp != 0x20)\n"
            "\t{\n"
            "\t\tif(FT_Load_Glyph(ft, 0, flags) != 0 ||\n"
            "\t\t   (ft->glyph->format == FT_GLYPH_FORMAT_OUTLINE && ft->glyph->outline.n_contours == 0))\n"
            "\t\t\tgi = FT_Get_Char_Index(ft, 0x25a1);\n"
            "\t}"
        )
        if old_nd not in ft_s:
            raise RuntimeError("0x25a1 fallback not found in ftfont.c")
        ft_s = ft_s.replace(old_nd, new_nd, 1)
        ft_p.write_text(ft_s, encoding="utf-8")

    lh_p = root / "src/gfx/text/layout_h.c"
    lh_s = lh_p.read_text(encoding="utf-8")
    old_lh = (
        "\t\telse\n"
        "\t\t{\n"
        "\t\t\twidth = dbcs ? cw : cw / 2;\n"
        "\t\t\tgap = 0;\n"
        "\t\t}"
    )
    new_lh = (
        "\t\telse\n"
        "\t\t{\n"
        "\t\t\twidth = dbcs ? cw : cw / 2;\n"
        "\t\t\tif(!dbcs && g.right + 1 > width && g.right + 1 <= cw)\n"
        "\t\t\t\twidth = g.right + 1;\n"
        "\t\t\tgap = 0;\n"
        "\t\t}"
    )
    if "g.right + 1 > width" not in lh_s:
        if old_lh not in lh_s:
            raise RuntimeError("non-proportional width block not found in layout_h.c")
        lh_s = lh_s.replace(old_lh, new_lh, 1)
        lh_p.write_text(lh_s, encoding="utf-8")

    im_p = root / "src/sys/inputmap.c"
    im_s = im_p.read_text(encoding="utf-8")
    old_im = "\to->input.steps.tapDelay = 0;"
    new_im = "\to->input.steps.tapDelay = 50;"
    if new_im not in im_s:
        if old_im not in im_s:
            raise RuntimeError("tapDelay = 0 not found in inputmap.c")
        im_s = im_s.replace(old_im, new_im, 1)
        im_p.write_text(im_s, encoding="utf-8")


def patch_ops_gfx2_c(root: Path) -> None:
    """P0: Implement 92 1B (Opcode_Gfx2_AlphaDilate) using an O(1)-per-pixel
    separable 2D sliding-window box sum with active Y-bounds cropping and fused
    interior erase (~30x faster than 4-nested-loop scatter dilation)."""
    p = root / "src/vm/ops_gfx2.c"
    s = p.read_text(encoding="utf-8")
    if "/* Separable O(1) AlphaDilate */" in s:
        return

    handler = (
        "/* 92 1B (1.640 on): dst, src, radius ->\n"
        " * Separable O(1) AlphaDilate:\n"
        " * Dilate src (PM_ARGB32 / PM_RGB32 / PM_GRAY8) alpha by box radius (0..8)\n"
        " * into a new PM_GRAY8 bitmap (src.w + 16) x (src.h + 16) centered at (8, 8),\n"
        " * then erase the interior using src alpha (outline / glow mask).\n"
        " * V34: Supports full 0..8 HD radii (32-bit accumulators, zero overflow) and\n"
        " * all source pixel modes so dstNo is always created for bsctrl._bp / snsctrl._bp. */\n"
        "static int Opcode_Gfx2_AlphaDilate(OpenBGI_t* o, Thread_t* t)\n"
        "{\n"
        "\tint radius = (int)Thread_Pop(t);\n"
        "\tint srcNo = (int)Thread_Pop(t);\n"
        "\tint dstNo = (int)Thread_Pop(t);\n"
        "\tBmp_t src, dst;\n"
        "\tuint8_t *alphaBuf, *padRow, *rowInk;\n"
        "\tuint32_t *scratch32, *ring, *curRow, *colAcc;\n"
        "\tsize_t needAlpha, needInk, needPad, needScratch;\n"
        "\tint w, h, win, outW, minY, maxY, x, y, uy, k, slot;\n"
        "\tint dstY0, dstY1, leftMargin, rightStart;\n"
        "\tif(!BmpMgr_GetInfo(o->gfx.bmpMgr, &src, srcNo) || !src.pixels || src.w <= 0 || src.h <= 0)\n"
        "\t{\n"
        "\t\tint32_t base[2];\n"
        "\t\tif(BmpMgr_GetBaseSize(o->gfx.bmpMgr, base, srcNo) && base[0] > 0 && base[1] > 0 &&\n"
        "\t\t   BmpMgr_Create(o->gfx.bmpMgr, dstNo, (int)base[0] + 16, (int)base[1] + 16, PM_GRAY8) &&\n"
        "\t\t   BmpMgr_GetInfo(o->gfx.bmpMgr, &dst, dstNo) && dst.pixels)\n"
        "\t\t\tmemset(dst.pixels, 0, (size_t)dst.pitch * (size_t)dst.h);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tw = src.w;\n"
        "\th = src.h;\n"
        "\tif(radius <= 0 || (src.mode != PM_ARGB32 && src.mode != PM_RGB32 && src.mode != PM_GRAY8))\n"
        "\t{\n"
        "\t\tif(BmpMgr_Create(o->gfx.bmpMgr, dstNo, w + 16, h + 16, PM_GRAY8) &&\n"
        "\t\t   BmpMgr_GetInfo(o->gfx.bmpMgr, &dst, dstNo) && dst.pixels)\n"
        "\t\t\tmemset(dst.pixels, 0, (size_t)dst.pitch * (size_t)dst.h);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tif(radius > 8)\n"
        "\t\tradius = 8;\n"
        "\tneedAlpha = (size_t)w * (size_t)h;\n"
        "\tneedInk = (size_t)h;\n"
        "\tif(o->perf.dilateAlphaCap < needAlpha)\n"
        "\t{\n"
        "\t\tBGI_Free(o->perf.dilateAlpha);\n"
        "\t\to->perf.dilateAlpha = (uint8_t*)BGI_Alloc(needAlpha);\n"
        "\t\to->perf.dilateAlphaCap = o->perf.dilateAlpha ? needAlpha : 0;\n"
        "\t}\n"
        "\tif(o->perf.dilateRowInkCap < needInk)\n"
        "\t{\n"
        "\t\tBGI_Free(o->perf.dilateRowInk);\n"
        "\t\to->perf.dilateRowInk = (uint8_t*)BGI_Alloc(needInk);\n"
        "\t\to->perf.dilateRowInkCap = o->perf.dilateRowInk ? needInk : 0;\n"
        "\t}\n"
        "\talphaBuf = o->perf.dilateAlpha;\n"
        "\trowInk = o->perf.dilateRowInk;\n"
        "\tif(!alphaBuf || !rowInk)\n"
        "\t{\n"
        "\t\tif(BmpMgr_Create(o->gfx.bmpMgr, dstNo, w + 16, h + 16, PM_GRAY8) &&\n"
        "\t\t   BmpMgr_GetInfo(o->gfx.bmpMgr, &dst, dstNo) && dst.pixels)\n"
        "\t\t\tmemset(dst.pixels, 0, (size_t)dst.pitch * (size_t)dst.h);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tminY = h;\n"
        "\tmaxY = -1;\n"
        "\tif(src.mode == PM_ARGB32)\n"
        "\t{\n"
        "\t\tfor(y = 0; y < h; y++)\n"
        "\t\t{\n"
        "\t\t\tconst uint32_t* srow = (const uint32_t*)(src.pixels + (size_t)y * (size_t)src.pitch);\n"
        "\t\t\tuint8_t* arow = alphaBuf + (size_t)y * (size_t)w;\n"
        "\t\t\tuint32_t rowOr = 0;\n"
        "\t\t\tfor(x = 0; x + 4 <= w; x += 4)\n"
        "\t\t\t{\n"
        "\t\t\t\tuint32_t p0 = srow[x], p1 = srow[x + 1], p2 = srow[x + 2], p3 = srow[x + 3];\n"
        "\t\t\t\tuint32_t m = (p0 | p1 | p2 | p3) >> 24;\n"
        "\t\t\t\tif(!m)\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tarow[x] = 0;\n"
        "\t\t\t\t\tarow[x + 1] = 0;\n"
        "\t\t\t\t\tarow[x + 2] = 0;\n"
        "\t\t\t\t\tarow[x + 3] = 0;\n"
        "\t\t\t\t}\n"
        "\t\t\t\telse\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tarow[x] = (uint8_t)(p0 >> 24);\n"
        "\t\t\t\t\tarow[x + 1] = (uint8_t)(p1 >> 24);\n"
        "\t\t\t\t\tarow[x + 2] = (uint8_t)(p2 >> 24);\n"
        "\t\t\t\t\tarow[x + 3] = (uint8_t)(p3 >> 24);\n"
        "\t\t\t\t\trowOr |= m;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tfor(; x < w; x++)\n"
        "\t\t\t{\n"
        "\t\t\t\tuint32_t a = srow[x] >> 24;\n"
        "\t\t\t\tarow[x] = (uint8_t)a;\n"
        "\t\t\t\trowOr |= a;\n"
        "\t\t\t}\n"
        "\t\t\trowInk[y] = (uint8_t)(rowOr != 0);\n"
        "\t\t\tif(rowOr)\n"
        "\t\t\t{\n"
        "\t\t\t\tif(y < minY)\n"
        "\t\t\t\t\tminY = y;\n"
        "\t\t\t\tmaxY = y;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\telse if(src.mode == PM_GRAY8)\n"
        "\t{\n"
        "\t\tfor(y = 0; y < h; y++)\n"
        "\t\t{\n"
        "\t\t\tconst uint8_t* srow = src.pixels + (size_t)y * (size_t)src.pitch;\n"
        "\t\t\tuint8_t* arow = alphaBuf + (size_t)y * (size_t)w;\n"
        "\t\t\tuint32_t rowOr = 0;\n"
        "\t\t\tmemcpy(arow, srow, (size_t)w);\n"
        "\t\t\tfor(x = 0; x < w; x++)\n"
        "\t\t\t\trowOr |= arow[x];\n"
        "\t\t\trowInk[y] = (uint8_t)(rowOr != 0);\n"
        "\t\t\tif(rowOr)\n"
        "\t\t\t{\n"
        "\t\t\t\tif(y < minY)\n"
        "\t\t\t\t\tminY = y;\n"
        "\t\t\t\tmaxY = y;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\telse\n"
        "\t{\n"
        "\t\tmemset(alphaBuf, 0xff, needAlpha);\n"
        "\t\tmemset(rowInk, 1, needInk);\n"
        "\t\tminY = 0;\n"
        "\t\tmaxY = h - 1;\n"
        "\t}\n"
        "\tif(!BmpMgr_Create(o->gfx.bmpMgr, dstNo, w + 16, h + 16, PM_GRAY8) ||\n"
        "\t   !BmpMgr_GetInfo(o->gfx.bmpMgr, &dst, dstNo) || !dst.pixels)\n"
        "\t{\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tif(minY > maxY)\n"
        "\t{\n"
        "\t\tmemset(dst.pixels, 0, (size_t)dst.pitch * (size_t)dst.h);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\twin = 2 * radius + 1;\n"
        "\toutW = w + 2 * radius;\n"
        "\tneedPad = (size_t)w + (size_t)(4 * radius + 2);\n"
        "\tneedScratch = (size_t)(win + 2) * (size_t)outW * sizeof(uint32_t);\n"
        "\tif(o->perf.dilatePadCap < needPad)\n"
        "\t{\n"
        "\t\tBGI_Free(o->perf.dilatePad);\n"
        "\t\to->perf.dilatePad = (uint8_t*)BGI_Alloc(needPad);\n"
        "\t\to->perf.dilatePadCap = o->perf.dilatePad ? needPad : 0;\n"
        "\t}\n"
        "\tif(o->perf.dilateScratchCap < needScratch)\n"
        "\t{\n"
        "\t\tBGI_Free(o->perf.dilateScratch);\n"
        "\t\to->perf.dilateScratch = (uint32_t*)BGI_Alloc(needScratch);\n"
        "\t\to->perf.dilateScratchCap = o->perf.dilateScratch ? needScratch : 0;\n"
        "\t}\n"
        "\tpadRow = o->perf.dilatePad;\n"
        "\tscratch32 = o->perf.dilateScratch;\n"
        "\tif(!padRow || !scratch32)\n"
        "\t{\n"
        "\t\tmemset(dst.pixels, 0, (size_t)dst.pitch * (size_t)dst.h);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tmemset(padRow, 0, (size_t)(2 * radius));\n"
        "\tmemset(padRow + 2 * radius + w, 0, (size_t)(2 * radius + 2));\n"
        "\tmemset(scratch32, 0, needScratch);\n"
        "\t/* Clear only top & bottom margin strips outside active rows [dstY0 .. dstY1] */\n"
        "\tdstY0 = (minY - radius) + 8;\n"
        "\tdstY1 = (maxY + radius) + 8;\n"
        "\tleftMargin = 8 - radius;\n"
        "\trightStart = leftMargin + outW;\n"
        "\tif(dstY0 > 0)\n"
        "\t\tmemset(dst.pixels, 0, (size_t)dstY0 * (size_t)dst.pitch);\n"
        "\tif(dstY1 + 1 < dst.h)\n"
        "\t\tmemset(dst.pixels + (size_t)(dstY1 + 1) * (size_t)dst.pitch, 0, (size_t)(dst.h - 1 - dstY1) * (size_t)dst.pitch);\n"
        "\tring = scratch32;\n"
        "\tcurRow = scratch32 + (size_t)win * (size_t)outW;\n"
        "\tcolAcc = curRow + (size_t)outW;\n"
        "\tslot = 0;\n"
        "\tfor(uy = minY - radius; uy <= maxY + radius; uy++)\n"
        "\t{\n"
        "\t\tint syIn = uy + radius;\n"
        "\t\tuint32_t* slotRow = ring + (size_t)slot * (size_t)outW;\n"
        "\t\tuint8_t* rowBase = dst.pixels + (size_t)(uy + 8) * (size_t)dst.pitch;\n"
        "\t\tuint8_t* drow = rowBase + (size_t)leftMargin;\n"
        "\t\tif(leftMargin > 0)\n"
        "\t\t\tmemset(rowBase, 0, (size_t)leftMargin);\n"
        "\t\tif(rightStart < dst.pitch)\n"
        "\t\t\tmemset(rowBase + rightStart, 0, (size_t)(dst.pitch - rightStart));\n"
        "\t\tif(syIn >= minY && syIn <= maxY && rowInk[syIn])\n"
        "\t\t{\n"
        "\t\t\tuint32_t acc = 0;\n"
        "\t\t\tmemcpy(padRow + 2 * radius, alphaBuf + (size_t)syIn * (size_t)w, (size_t)w);\n"
        "\t\t\tfor(k = 0; k < win; k++)\n"
        "\t\t\t\tacc += padRow[k];\n"
        "\t\t\tfor(x = 0; x < outW; x++)\n"
        "\t\t\t{\n"
        "\t\t\t\tcurRow[x] = acc;\n"
        "\t\t\t\tacc = acc + padRow[x + win] - padRow[x];\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t\telse\n"
        "\t\t{\n"
        "\t\t\tmemset(curRow, 0, (size_t)outW * sizeof(uint32_t));\n"
        "\t\t}\n"
        "\t\tfor(x = 0; x < outW; x++)\n"
        "\t\t{\n"
        "\t\t\tuint32_t v = colAcc[x] + curRow[x] - slotRow[x];\n"
        "\t\t\tcolAcc[x] = v;\n"
        "\t\t\tslotRow[x] = curRow[x];\n"
        "\t\t\tdrow[x] = (uint8_t)(v > 255u ? 255u : v);\n"
        "\t\t}\n"
        "\t\tif(uy >= minY && uy <= maxY && rowInk[uy])\n"
        "\t\t{\n"
        "\t\t\tconst uint8_t* arow = alphaBuf + (size_t)uy * (size_t)w;\n"
        "\t\t\tuint8_t* erow = drow + radius;\n"
        "\t\t\tfor(x = 0; x + 8 <= w; )\n"
        "\t\t\t{\n"
        "\t\t\t\tuint64_t a64;\n"
        "\t\t\t\tmemcpy(&a64, arow + x, 8);\n"
        "\t\t\t\tif(!a64)\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tx += 8;\n"
        "\t\t\t\t\tcontinue;\n"
        "\t\t\t\t}\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tint end = x + 8;\n"
        "\t\t\t\t\tfor(; x < end; x++)\n"
        "\t\t\t\t\t{\n"
        "\t\t\t\t\t\tuint32_t a = arow[x];\n"
        "\t\t\t\t\t\tif(a)\n"
        "\t\t\t\t\t\t\terow[x] = (uint8_t)(((uint32_t)erow[x] * (0x100u - a)) >> 8);\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tfor(; x < w; x++)\n"
        "\t\t\t{\n"
        "\t\t\t\tuint32_t a = arow[x];\n"
        "\t\t\t\tif(a)\n"
        "\t\t\t\t\terow[x] = (uint8_t)(((uint32_t)erow[x] * (0x100u - a)) >> 8);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t\tslot++;\n"
        "\t\tif(slot == win)\n"
        "\t\t\tslot = 0;\n"
        "\t}\n"
        "\treturn 0;\n"
        "}\n\n"
        "static int Opcode_Gfx2_Text("
    )

    if "Opcode_Gfx2_AlphaDilate" in s:
        s = re.sub(
            r"/\* 92 1B \(1\.640 on\):.*?static int Opcode_Gfx2_Text\(",
            handler,
            s,
            count=1,
            flags=re.DOTALL,
        )
    else:
        if "static int Opcode_Gfx2_Text(" not in s:
            raise RuntimeError("Opcode_Gfx2_Text not found in ops_gfx2.c")
        s = s.replace("static int Opcode_Gfx2_Text(", handler, 1)

        old_tab = "\t\t{0x1A, Opcode_Gfx2_AlphaToScreenGray, GEN_1_492, GEN_LAST},"
        new_tab = (
            "\t\t{0x1A, Opcode_Gfx2_AlphaToScreenGray, GEN_1_492, GEN_LAST},\n"
            "\t\t{0x1B, Opcode_Gfx2_AlphaDilate, GEN_1_640, GEN_LAST},"
        )
        if old_tab not in s:
            raise RuntimeError("0x1A entry not found in Vm_Optable92Init")
        s = s.replace(old_tab, new_tab, 1)

    p.write_text(s, encoding="utf-8")


def patch_layout_common_c(root: Path) -> None:
    """P0: Replace 4-nested-loop Layout_PaintOutline with separable O(1) sliding sum."""
    p = root / "src/gfx/text/layout_common.c"
    s = p.read_text(encoding="utf-8")
    if "/* Separable Layout_PaintOutline */" in s:
        return
    old = (
        "static void Layout_PaintOutline(Bmp_t* dst, const Bmp_t* glyph, int sdx, int sdy, uint32_t colour)\n"
        "{\n"
        "\tint x, y, i, j;\n"
        "\tcolour &= 0xffffffu;\n"
        "\tfor(y = 0; y < dst->h; y++)\n"
        "\t{\n"
        "\t\tuint32_t* d = (uint32_t*)(dst->pixels + (size_t)y * dst->pitch);\n"
        "\t\tfor(x = 0; x < dst->w; x++)\n"
        "\t\t{\n"
        "\t\t\tint sum = 0;\n"
        "\t\t\tfor(j = y - 2 * sdy; j <= y; j++)\n"
        "\t\t\t{\n"
        "\t\t\t\tconst uint32_t* row;\n"
        "\t\t\t\tif(j < 0 || j >= glyph->h)\n"
        "\t\t\t\t\tcontinue;\n"
        "\t\t\t\trow = (const uint32_t*)(glyph->pixels + (size_t)j * glyph->pitch);\n"
        "\t\t\t\tfor(i = x - 2 * sdx; i <= x; i++)\n"
        "\t\t\t\t\tif(i >= 0 && i < glyph->w)\n"
        "\t\t\t\t\t\tsum += (int)(row[i] >> 24);\n"
        "\t\t\t}\n"
        "\t\t\tif(sum > 0xff)\n"
        "\t\t\t\tsum = 0xff;\n"
        "\t\t\td[x] = ((uint32_t)sum << 24) | colour;\n"
        "\t\t}\n"
        "\t}\n"
        "}"
    )
    new = (
        "/* Separable Layout_PaintOutline */\n"
        "static void Layout_PaintOutline(Bmp_t* dst, const Bmp_t* glyph, int sdx, int sdy, uint32_t colour)\n"
        "{\n"
        "\tint x, y, i, j;\n"
        "\tcolour &= 0xffffffu;\n"
        "\tif(sdx >= 0 && sdy >= 0 && dst->w > 0 && dst->h > 0 && dst->w <= 128 && glyph->w > 0 && glyph->h > 0 && sdy <= 4 && sdx <= 4)\n"
        "\t{\n"
        "\t\tint winX = 2 * sdx + 1, winY = 2 * sdy + 1;\n"
        "\t\tuint16_t ring[9][128];\n"
        "\t\tuint16_t curRow[128];\n"
        "\t\tuint16_t colAcc[128];\n"
        "\t\tint slot = 0;\n"
        "\t\tmemset(ring, 0, (size_t)winY * sizeof(ring[0]));\n"
        "\t\tmemset(colAcc, 0, (size_t)dst->w * sizeof(uint16_t));\n"
        "\t\tfor(y = 0; y < dst->h; y++)\n"
        "\t\t{\n"
        "\t\t\tuint32_t* d = (uint32_t*)(dst->pixels + (size_t)y * (size_t)dst->pitch);\n"
        "\t\t\tuint16_t* slotRow = ring[slot];\n"
        "\t\t\tif(y < glyph->h)\n"
        "\t\t\t{\n"
        "\t\t\t\tconst uint32_t* grow = (const uint32_t*)(glyph->pixels + (size_t)y * (size_t)glyph->pitch);\n"
        "\t\t\t\tuint16_t acc = 0;\n"
        "\t\t\t\tfor(x = 0; x < dst->w; x++)\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tint outIdx = x - winX;\n"
        "\t\t\t\t\tif(x < glyph->w)\n"
        "\t\t\t\t\t\tacc = (uint16_t)(acc + (uint16_t)(grow[x] >> 24));\n"
        "\t\t\t\t\tif(outIdx >= 0 && outIdx < glyph->w)\n"
        "\t\t\t\t\t\tacc = (uint16_t)(acc - (uint16_t)(grow[outIdx] >> 24));\n"
        "\t\t\t\t\tcurRow[x] = acc;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\telse\n"
        "\t\t\t{\n"
        "\t\t\t\tmemset(curRow, 0, (size_t)dst->w * sizeof(uint16_t));\n"
        "\t\t\t}\n"
        "\t\t\tfor(x = 0; x < dst->w; x++)\n"
        "\t\t\t{\n"
        "\t\t\t\tuint32_t v = (uint32_t)colAcc[x] + (uint32_t)curRow[x] - (uint32_t)slotRow[x];\n"
        "\t\t\t\tcolAcc[x] = (uint16_t)v;\n"
        "\t\t\t\tslotRow[x] = curRow[x];\n"
        "\t\t\t\tif(v > 0xffu)\n"
        "\t\t\t\t\tv = 0xffu;\n"
        "\t\t\t\td[x] = (v << 24) | colour;\n"
        "\t\t\t}\n"
        "\t\t\tslot++;\n"
        "\t\t\tif(slot == winY)\n"
        "\t\t\t\tslot = 0;\n"
        "\t\t}\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tfor(y = 0; y < dst->h; y++)\n"
        "\t{\n"
        "\t\tuint32_t* d = (uint32_t*)(dst->pixels + (size_t)y * dst->pitch);\n"
        "\t\tfor(x = 0; x < dst->w; x++)\n"
        "\t\t{\n"
        "\t\t\tint sum = 0;\n"
        "\t\t\tfor(j = y - 2 * sdy; j <= y; j++)\n"
        "\t\t\t{\n"
        "\t\t\t\tconst uint32_t* row;\n"
        "\t\t\t\tif(j < 0 || j >= glyph->h)\n"
        "\t\t\t\t\tcontinue;\n"
        "\t\t\t\trow = (const uint32_t*)(glyph->pixels + (size_t)j * glyph->pitch);\n"
        "\t\t\t\tfor(i = x - 2 * sdx; i <= x; i++)\n"
        "\t\t\t\t\tif(i >= 0 && i < glyph->w)\n"
        "\t\t\t\t\t\tsum += (int)(row[i] >> 24);\n"
        "\t\t\t}\n"
        "\t\t\tif(sum > 0xff)\n"
        "\t\t\t\tsum = 0xff;\n"
        "\t\t\td[x] = ((uint32_t)sum << 24) | colour;\n"
        "\t\t}\n"
        "\t}\n"
        "}"
    )
    if old not in s:
        raise RuntimeError("Layout_PaintOutline not found in layout_common.c")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")


def patch_font_cache(root: Path) -> None:
    """P0: Expand default glyph cache 64 -> 2048 slots (min 1024), replace O(N)
    linked-list search with O(1) 1024-bucket hash + doubly-linked O(1) LRU, and
    cache glyph advance widths to bypass repeated FreeType FT_Load_Glyph calls."""
    fh = root / "src/include/bgi/gfx/font.h"
    fhs = fh.read_text(encoding="utf-8")
    if "hashBuckets[1024]" not in fhs:
        old_slot = (
            "typedef struct GlyphSlot // one entry of the glyph cache\n"
            "{\n"
            "\tGlyph_t g;\n"
            "\tstruct GlyphSlot* next; // the next less recently used glyph\n"
            "} GlyphSlot_t;"
        )
        new_slot = (
            "typedef struct GlyphSlot // one entry of the glyph cache\n"
            "{\n"
            "\tGlyph_t g;\n"
            "\tstruct GlyphSlot* next; // the next less recently used glyph\n"
            "\tstruct GlyphSlot* prev; // previous more recently used glyph\n"
            "\tint32_t hashNext;       // next slot index in hash bucket, -1 end\n"
            "\tint32_t slotIdx;        // index in f->slots[]\n"
            "\tint32_t advance;        // cached FontRaster_Advance (-1 unmeasured)\n"
            "\tint32_t advScale;       // o->font.aaScale when advance was measured\n"
            "} GlyphSlot_t;"
        )
        if old_slot not in fhs:
            raise RuntimeError("GlyphSlot_t not found in font.h")
        fhs = fhs.replace(old_slot, new_slot, 1)

        old_fr = (
            "\tGlyphSlot_t* lru;   // most recently used glyph\n"
            "\tGlyphSlot_t* slots; // capacity entries"
        )
        new_fr = (
            "\tGlyphSlot_t* lru;        // most recently used glyph\n"
            "\tGlyphSlot_t* lruTail;    // least recently used glyph\n"
            "\tint32_t hashBuckets[1024]; // O(1) code -> slotIdx buckets (-1 empty)\n"
            "\tGlyphSlot_t* slots;      // capacity entries"
        )
        if old_fr not in fhs:
            raise RuntimeError("FontRaster_t lru fields not found in font.h")
        fhs = fhs.replace(old_fr, new_fr, 1)
        fh.write_text(fhs, encoding="utf-8")

    fc = root / "src/gfx/font.c"
    fcs = fc.read_text(encoding="utf-8")
    if "/* O(1) Hashed Glyph Cache */" not in fcs:
        old_alloc = (
            "static void FontRaster_AllocCells(FontRaster_t* f, int size, int capacity)\n"
            "{\n"
            "\tint i;\n"
            "\tf->cellW = size * 2;\n"
            "\tf->cellBytes = f->cellW * size;\n"
            "\tBGI_Free(f->pool);\n"
            "\tf->pool = (uint8_t*)BGI_Alloc((size_t)f->cellBytes * (size_t)capacity);\n"
            "\tBGI_Free(f->slots);\n"
            "\tf->slots = (GlyphSlot_t*)BGI_Alloc((size_t)capacity * sizeof(GlyphSlot_t));\n"
            "\tf->capacity = capacity;\n"
            "\tf->used = 0;\n"
            "\tf->lru = NULL;\n"
            "\tfor(i = 0; i < capacity; i++)\n"
            "\t{\n"
            "\t\tmemset(&f->slots[i], 0, sizeof f->slots[i]);\n"
            "\t\tf->slots[i].g.pixels = f->pool + (size_t)i * f->cellBytes;\n"
            "\t}\n"
            "}"
        )
        new_alloc = (
            "static uint32_t GlyphBucket(int code)\n"
            "{\n"
            "\treturn (((uint32_t)code * 2654435761u) >> 22) & 1023u;\n"
            "}\n\n"
            "static void FontRaster_AllocCells(FontRaster_t* f, int size, int capacity)\n"
            "{\n"
            "\tint i;\n"
            "\tif(capacity < 1024)\n"
            "\t\tcapacity = 1024;\n"
            "\tf->cellW = size * 2;\n"
            "\tf->cellBytes = f->cellW * size;\n"
            "\tBGI_Free(f->pool);\n"
            "\tf->pool = (uint8_t*)BGI_Alloc((size_t)f->cellBytes * (size_t)capacity);\n"
            "\tBGI_Free(f->slots);\n"
            "\tf->slots = (GlyphSlot_t*)BGI_Alloc((size_t)capacity * sizeof(GlyphSlot_t));\n"
            "\tf->capacity = capacity;\n"
            "\tf->used = 0;\n"
            "\tf->lru = NULL;\n"
            "\tf->lruTail = NULL;\n"
            "\tfor(i = 0; i < 1024; i++)\n"
            "\t\tf->hashBuckets[i] = -1;\n"
            "\tfor(i = 0; i < capacity; i++)\n"
            "\t{\n"
            "\t\tmemset(&f->slots[i], 0, sizeof f->slots[i]);\n"
            "\t\tf->slots[i].g.pixels = f->pool + (size_t)i * f->cellBytes;\n"
            "\t\tf->slots[i].slotIdx = i;\n"
            "\t\tf->slots[i].hashNext = -1;\n"
            "\t\tf->slots[i].advance = -1;\n"
            "\t}\n"
            "}"
        )
        if old_alloc not in fcs:
            raise RuntimeError("FontRaster_AllocCells not found in font.c")
        fcs = fcs.replace(old_alloc, new_alloc, 1)

        old_glyph = (
            "const Glyph_t* FontRaster_Glyph(OpenBGI_t* o, FontRaster_t* f, Glyph_t* out, int code)\n"
            "{\n"
            "\tGlyphSlot_t *prev = NULL, *s = f->lru;\n"
            "\tint i;\n"
            "\tfor(i = 0; i < f->used && s; i++)\n"
            "\t{\n"
            "\t\tif(s->g.code == code)\n"
            "\t\t\tbreak;\n"
            "\t\tprev = s;\n"
            "\t\ts = s->next;\n"
            "\t}\n"
            "\tif(i < f->used && s)\n"
            "\t{ // hit: unlink\n"
            "\t\tif(prev)\n"
            "\t\t\tprev->next = s->next;\n"
            "\t\telse\n"
            "\t\t\tf->lru = s->next;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tif(f->used < f->capacity)\n"
            "\t\t\ts = &f->slots[f->used++];\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\ts = prev; // the tail becomes the new head\n"
            "\t\t\tif(!s)\n"
            "\t\t\t\ts = &f->slots[0];\n"
            "\t\t}\n"
            "\t\ts->g.code = code;\n"
            "\t\ts->g.dbcs = code >= 0x100;\n"
            "\t\tFontRaster_Render(o, f, &s->g, s->g.pixels, code);\n"
            "\t}\n"
            "\ts->next = f->lru;\n"
            "\tf->lru = s;\n"
            "\t*out = s->g;\n"
            "\treturn out;\n"
            "}\n"
            "\n"
            "/* the font's own advance of `code` (see font.h): the typeface measures at\n"
            " * the oversampled size, so the value is scaled back down */\n"
            "int FontRaster_Advance(OpenBGI_t* o, FontRaster_t* f, int code)\n"
            "{\n"
            "\tchar str[8];\n"
            "\tint len;\n"
            "\tif(!f || !f->os)\n"
            "\t\treturn 0;\n"
            "\tlen = TextPutChar(o, str, (uint32_t)code);\n"
            "\tstr[len] = 0;\n"
            "\treturn Typeface_Advance(f->os, str, len) / o->font.aaScale;\n"
            "}"
        )
        new_glyph = (
            "/* O(1) Hashed Glyph Cache */\n"
            "static GlyphSlot_t* FontRaster_FindSlot(FontRaster_t* f, int code)\n"
            "{\n"
            "\tuint32_t b = GlyphBucket(code);\n"
            "\tint32_t idx = f->hashBuckets[b];\n"
            "\twhile(idx >= 0)\n"
            "\t{\n"
            "\t\tGlyphSlot_t* s = &f->slots[idx];\n"
            "\t\tif(s->g.code == code)\n"
            "\t\t\treturn s;\n"
            "\t\tidx = s->hashNext;\n"
            "\t}\n"
            "\treturn NULL;\n"
            "}\n\n"
            "const Glyph_t* FontRaster_Glyph(OpenBGI_t* o, FontRaster_t* f, Glyph_t* out, int code)\n"
            "{\n"
            "\tGlyphSlot_t* s = FontRaster_FindSlot(f, code);\n"
            "\tif(s)\n"
            "\t{\n"
            "\t\tif(s != f->lru)\n"
            "\t\t{\n"
            "\t\t\tif(s->prev)\n"
            "\t\t\t\ts->prev->next = s->next;\n"
            "\t\t\tif(s->next)\n"
            "\t\t\t\ts->next->prev = s->prev;\n"
            "\t\t\telse\n"
            "\t\t\t\tf->lruTail = s->prev;\n"
            "\t\t\ts->prev = NULL;\n"
            "\t\t\ts->next = f->lru;\n"
            "\t\t\tif(f->lru)\n"
            "\t\t\t\tf->lru->prev = s;\n"
            "\t\t\tf->lru = s;\n"
            "\t\t\tif(!f->lruTail)\n"
            "\t\t\t\tf->lruTail = s;\n"
            "\t\t}\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tuint32_t nb = GlyphBucket(code);\n"
            "\t\tif(f->used < f->capacity)\n"
            "\t\t{\n"
            "\t\t\ts = &f->slots[f->used++];\n"
            "\t\t}\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\tuint32_t ob;\n"
            "\t\t\tint32_t* link;\n"
            "\t\t\ts = f->lruTail ? f->lruTail : &f->slots[0];\n"
            "\t\t\tob = GlyphBucket(s->g.code);\n"
            "\t\t\tfor(link = &f->hashBuckets[ob]; *link >= 0; link = &f->slots[*link].hashNext)\n"
            "\t\t\t{\n"
            "\t\t\t\tif(*link == s->slotIdx)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\t*link = s->hashNext;\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tif(s->prev)\n"
            "\t\t\t\ts->prev->next = s->next;\n"
            "\t\t\telse\n"
            "\t\t\t\tf->lru = s->next;\n"
            "\t\t\tif(s->next)\n"
            "\t\t\t\ts->next->prev = s->prev;\n"
            "\t\t\telse\n"
            "\t\t\t\tf->lruTail = s->prev;\n"
            "\t\t}\n"
            "\t\ts->g.code = code;\n"
            "\t\ts->g.dbcs = code >= 0x100;\n"
            "\t\ts->advance = -1;\n"
            "\t\ts->advScale = 0;\n"
            "\t\tFontRaster_Render(o, f, &s->g, s->g.pixels, code);\n"
            "\t\ts->hashNext = f->hashBuckets[nb];\n"
            "\t\tf->hashBuckets[nb] = s->slotIdx;\n"
            "\t\ts->prev = NULL;\n"
            "\t\ts->next = f->lru;\n"
            "\t\tif(f->lru)\n"
            "\t\t\tf->lru->prev = s;\n"
            "\t\tf->lru = s;\n"
            "\t\tif(!f->lruTail)\n"
            "\t\t\tf->lruTail = s;\n"
            "\t}\n"
            "\t*out = s->g;\n"
            "\treturn out;\n"
            "}\n\n"
            "int FontRaster_Advance(OpenBGI_t* o, FontRaster_t* f, int code)\n"
            "{\n"
            "\tGlyphSlot_t* s;\n"
            "\tchar str[8];\n"
            "\tint len, adv;\n"
            "\tif(!f || !f->os)\n"
            "\t\treturn 0;\n"
            "\ts = FontRaster_FindSlot(f, code);\n"
            "\tif(s && s->advance >= 0 && s->advScale == o->font.aaScale)\n"
            "\t\treturn (int)s->advance;\n"
            "\tlen = TextPutChar(o, str, (uint32_t)code);\n"
            "\tstr[len] = 0;\n"
            "\tadv = Typeface_Advance(f->os, str, len) / o->font.aaScale;\n"
            "\tif(s)\n"
            "\t{\n"
            "\t\ts->advance = (int32_t)adv;\n"
            "\t\ts->advScale = (int32_t)o->font.aaScale;\n"
            "\t}\n"
            "\treturn adv;\n"
            "}"
        )
        if old_glyph not in fcs:
            raise RuntimeError("FontRaster_Glyph / FontRaster_Advance not found in font.c")
        fcs = fcs.replace(old_glyph, new_glyph, 1)

        old_def = "\tc->defaultAmount = 0x40;"
        new_def = "\tc->defaultAmount = 2048;"
        if old_def not in fcs:
            raise RuntimeError("defaultAmount = 0x40 not found in font.c")
        fcs = fcs.replace(old_def, new_def, 1)
        fc.write_text(fcs, encoding="utf-8")


def patch_sound_streaming(root: Path) -> None:
    """P1: Fast Wm_ApplyGain (unity-gain early return, zero-gain memset, Q15 fixed-point)."""
    pcm_p = root / "src/snd/bw/pcm.c"
    pcm_s = pcm_p.read_text(encoding="utf-8")
    if "/* Fast Wm_ApplyGain */" not in pcm_s:
        old_gain = (
            "void Wm_ApplyGain(const WmStream_t* s, int16_t* p, uint32_t samples)\n"
            "{\n"
            "\tuint32_t i;\n"
            "\tfor(i = 0; i < samples; i++)\n"
            "\t{\n"
            "\t\tint32_t v = BGI_Ftol((double)p[i] * s->gain);\n"
            "\t\tif(v < -0x8000)\n"
            "\t\t\tv = -0x8000;\n"
            "\t\telse if(v > 0x7fff)\n"
            "\t\t\tv = 0x7fff;\n"
            "\t\tp[i] = (int16_t)v;\n"
            "\t}\n"
            "}"
        )
        new_gain = (
            "/* Fast Wm_ApplyGain */\n"
            "void Wm_ApplyGain(const WmStream_t* s, int16_t* p, uint32_t samples)\n"
            "{\n"
            "\tuint32_t i;\n"
            "\tint32_t gainQ15;\n"
            "\tif(s->gain == 1.0)\n"
            "\t\treturn;\n"
            "\tif(s->gain == 0.0)\n"
            "\t{\n"
            "\t\tmemset(p, 0, (size_t)samples * sizeof(int16_t));\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tgainQ15 = BGI_Ftol(s->gain * 32768.0);\n"
            "\tfor(i = 0; i < samples; i++)\n"
            "\t{\n"
            "\t\tint32_t v = (int32_t)(((int64_t)p[i] * (int64_t)gainQ15) >> 15);\n"
            "\t\tif(v < -0x8000)\n"
            "\t\t\tv = -0x8000;\n"
            "\t\telse if(v > 0x7fff)\n"
            "\t\t\tv = 0x7fff;\n"
            "\t\tp[i] = (int16_t)v;\n"
            "\t}\n"
            "}"
        )
        if old_gain not in pcm_s:
            raise RuntimeError("Wm_ApplyGain not found in pcm.c")
        pcm_p.write_text(pcm_s.replace(old_gain, new_gain, 1), encoding="utf-8")


def patch_arc_cache(root: Path) -> None:
    """P1: Add O(1) FNV-1a entry hash table and persistent open File_t handle
    to FileSet_t in file.h / arc.c so archive reads require zero stat/fopen/fclose."""
    fh = root / "src/include/bgi/file.h"
    fhs = fh.read_text(encoding="utf-8")
    if "File_t dataFile;" not in fhs:
        old_fs = (
            "\tint count;           // entries in the index\n"
            "\tuint32_t dataBase;   // where the data starts: 16 + the index (32 or 0x80 bytes per entry)\n"
            "\tArcEntry_t* entries; // the index, count entries"
        )
        new_fs = (
            "\tint count;            // entries in the index\n"
            "\tuint32_t dataBase;    // where the data starts: 16 + the index (32 or 0x80 bytes per entry)\n"
            "\tArcEntry_t* entries;  // the index, count entries\n"
            "\tint32_t* hashBuckets; // O(1) FNV-1a hash buckets over entries[]\n"
            "\tint32_t* hashNext;    // next entry index in bucket chain\n"
            "\tuint32_t hashMask;    // bucket count - 1\n"
            "\tFile_t dataFile;      // persistent open archive stream"
        )
        if old_fs not in fhs:
            raise RuntimeError("struct FileSet fields not found in file.h")
        fh.write_text(fhs.replace(old_fs, new_fs, 1), encoding="utf-8")

    ap = root / "src/fs/arc.c"
    acs = ap.read_text(encoding="utf-8")
    if "FileSet_FindEntry" not in acs:
        old_ctor = (
            "static void FileSet_BaseCtor(FileSet_t* s)\n"
            "{\n"
            "\tmemset(s, 0, 0x11c); // 0x11c: the original's object size; the allocation is zeroed anyway\n"
            "\ts->vt = &FileSet_Vtbl;\n"
            "\ts->loaded = 0;\n"
            "\ts->next = NULL;\n"
            "\ts->entries = NULL;\n"
            "}"
        )
        new_ctor = (
            "#define ARC_OPEN_POOL_MAX 32\n"
            "static FileSet_t* g_arcOpenPool[ARC_OPEN_POOL_MAX];\n"
            "static uint32_t g_arcOpenStamp[ARC_OPEN_POOL_MAX];\n"
            "static uint32_t g_arcOpenClock = 1u;\n\n"
            "static void ArcPool_Release(FileSet_t* s)\n"
            "{\n"
            "\tint i;\n"
            "\tfor(i = 0; i < ARC_OPEN_POOL_MAX; i++)\n"
            "\t\tif(g_arcOpenPool[i] == s)\n"
            "\t\t{\n"
            "\t\t\tg_arcOpenPool[i] = NULL;\n"
            "\t\t\tg_arcOpenStamp[i] = 0;\n"
            "\t\t}\n"
            "}\n\n"
            "static void ArcPool_Touch(FileSet_t* s)\n"
            "{\n"
            "\tint i, best = 0;\n"
            "\tuint32_t oldest = 0xffffffffu;\n"
            "\tfor(i = 0; i < ARC_OPEN_POOL_MAX; i++)\n"
            "\t{\n"
            "\t\tif(g_arcOpenPool[i] == s)\n"
            "\t\t{\n"
            "\t\t\tg_arcOpenStamp[i] = g_arcOpenClock++;\n"
            "\t\t\treturn;\n"
            "\t\t}\n"
            "\t\tif(!g_arcOpenPool[i])\n"
            "\t\t{\n"
            "\t\t\tbest = i;\n"
            "\t\t\toldest = 0;\n"
            "\t\t}\n"
            "\t\telse if(g_arcOpenStamp[i] < oldest)\n"
            "\t\t{\n"
            "\t\t\toldest = g_arcOpenStamp[i];\n"
            "\t\t\tbest = i;\n"
            "\t\t}\n"
            "\t}\n"
            "\tif(g_arcOpenPool[best] && g_arcOpenPool[best] != s)\n"
            "\t\tFile_Close(&g_arcOpenPool[best]->dataFile);\n"
            "\tg_arcOpenPool[best] = s;\n"
            "\tg_arcOpenStamp[best] = g_arcOpenClock++;\n"
            "}\n\n"
            "static uint32_t ArcHashName(const char* name)\n"
            "{\n"
            "\tuint32_t h = 2166136261u;\n"
            "\tconst unsigned char* p = (const unsigned char*)name;\n"
            "\twhile(*p)\n"
            "\t{\n"
            "\t\th ^= (uint32_t)*p++;\n"
            "\t\th *= 16777619u;\n"
            "\t}\n"
            "\treturn h;\n"
            "}\n\n"
            "static void FileSet_BaseCtor(FileSet_t* s)\n"
            "{\n"
            "\tmemset(s, 0, sizeof(*s));\n"
            "\ts->vt = &FileSet_Vtbl;\n"
            "\ts->loaded = 0;\n"
            "\ts->next = NULL;\n"
            "\ts->entries = NULL;\n"
            "\ts->hashBuckets = NULL;\n"
            "\ts->hashNext = NULL;\n"
            "\ts->hashMask = 0;\n"
            "\tFile_Ctor(&s->dataFile);\n"
            "}"
        )
        if old_ctor not in acs:
            raise RuntimeError("FileSet_BaseCtor not found in arc.c")
        acs = acs.replace(old_ctor, new_ctor, 1)

        old_dtor = (
            "\tBGI_Free(s->entries);\n"
            "\ts->entries = NULL;\n"
            "}"
        )
        new_dtor = (
            "\tArcPool_Release(s);\n"
            "\tFile_Close(&s->dataFile);\n"
            "\tFile_Dtor(&s->dataFile);\n"
            "\tBGI_Free(s->hashBuckets);\n"
            "\ts->hashBuckets = NULL;\n"
            "\tBGI_Free(s->hashNext);\n"
            "\ts->hashNext = NULL;\n"
            "\ts->hashMask = 0;\n"
            "\tBGI_Free(s->entries);\n"
            "\ts->entries = NULL;\n"
            "}"
        )
        if old_dtor not in acs:
            raise RuntimeError("FileSet_BaseDtor tail not found in arc.c")
        acs = acs.replace(old_dtor, new_dtor, 1)

        old_load_tail = (
            "\t\tBGI_Free(raw);\n"
            "\t\tstrcpy(s->name, path);\n"
            "\t\tSjisStrLwr(o, s->name);\n"
            "\t\ts->loaded = 1;\n"
            "\t\tFile_Close(&f);\n"
            "\t}\n"
            "\tFile_Dtor(&f);\n"
            "\treturn r;\n"
            "}"
        )
        new_load_tail = (
            "\t\tBGI_Free(raw);\n"
            "\t\t{\n"
            "\t\t\tuint32_t buckets = 64u, b;\n"
            "\t\t\twhile(buckets < (uint32_t)s->count * 2u && buckets < 0x100000u)\n"
            "\t\t\t\tbuckets <<= 1;\n"
            "\t\t\ts->hashMask = buckets - 1u;\n"
            "\t\t\ts->hashBuckets = (int32_t*)BGI_Alloc((size_t)buckets * sizeof(int32_t));\n"
            "\t\t\ts->hashNext = (int32_t*)BGI_Alloc((size_t)(s->count ? s->count : 1) * sizeof(int32_t));\n"
            "\t\t\tfor(b = 0; b < buckets; b++)\n"
            "\t\t\t\ts->hashBuckets[b] = -1;\n"
            "\t\t\tfor(i = s->count - 1; i >= 0; i--)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t hb = ArcHashName(s->entries[i].name) & s->hashMask;\n"
            "\t\t\t\ts->hashNext[i] = s->hashBuckets[hb];\n"
            "\t\t\t\ts->hashBuckets[hb] = i;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tstrcpy(s->name, path);\n"
            "\t\tSjisStrLwr(o, s->name);\n"
            "\t\ts->loaded = 1;\n"
            "\t\tArcPool_Release(s);\n"
            "\t\tFile_Close(&s->dataFile);\n"
            "\t\ts->dataFile = f;\n"
            "\t\tf.h = NULL;\n"
            "\t\tArcPool_Touch(s);\n"
            "\t}\n"
            "\tFile_Dtor(&f);\n"
            "\treturn r;\n"
            "}"
        )
        if old_load_tail not in acs:
            raise RuntimeError("FileSet_LoadIndex tail not found in arc.c")
        acs = acs.replace(old_load_tail, new_load_tail, 1)

        old_ops = (
            "// 1 when the archive has an entry of that name (case-insensitive)\n"
            "static int FileSet_Contains(OpenBGI_t* o, FileSet_t* s, const char* name)\n"
            "{\n"
            "\tchar buf[0x104];\n"
            "\tint i;\n"
            "\tstrcpy(buf, name);\n"
            "\tSjisStrLwr(o, buf);\n"
            "\tfor(i = 0; i < s->count; i++)\n"
            "\t\tif(strcmp(s->entries[i].name, buf) == 0)\n"
            "\t\t\treturn 1;\n"
            "\treturn 0;\n"
            "}\n"
            "\n"
            "// copies the archive name to dst (when given) if `name` exists; 1 when it does\n"
            "static int FileSet_ArcNameFor(OpenBGI_t* o, FileSet_t* s, char* dst, const char* name)\n"
            "{\n"
            "\tif(s->vt->contains(o, s, name) && dst)\n"
            "\t\tstrcpy(dst, s->name);\n"
            "\treturn s->vt->contains(o, s, name);\n"
            "}\n"
            "\n"
            "/*\n"
            " * Read `size` bytes from offset `off` of the entry `name` into dst; size 0\n"
            " * means \"the whole entry\".  Returns the number of bytes read, or\n"
            " * ARC_ERR_NOT_FOUND (no such entry), ARC_ERR_OPEN (the archive file cannot\n"
            " * be opened), ARC_ERR_OFFSET (size larger than the entry) or ARC_ERR_RANGE\n"
            " * (off + size beyond the entry).  With dst == NULL nothing is read and the\n"
            " * size that would have been read is returned.\n"
            " */\n"
            "static uint32_t FileSet_ReadRange(OpenBGI_t* o, FileSet_t* s, void* dst, const char* name, uint32_t off, uint32_t size)\n"
            "{\n"
            "\tchar buf[0x104];\n"
            "\tint i;\n"
            "\tFile_t f;\n"
            "\tuint32_t r;\n"
            "\tArcEntry_t* e;\n"
            "\n"
            "\tstrcpy(buf, name);\n"
            "\tSjisStrLwr(o, buf);\n"
            "\tfor(i = 0; i < s->count; i++)\n"
            "\t\tif(strcmp(s->entries[i].name, buf) == 0)\n"
            "\t\t\tbreak;\n"
            "\tif(i >= s->count)\n"
            "\t\treturn ARC_ERR_NOT_FOUND;\n"
            "\te = &s->entries[i];\n"
            "\n"
            "\tFile_Ctor(&f);\n"
            "\tif(!File_OpenRead(o, &f, s->name))\n"
            "\t{\n"
            "\t\tr = ARC_ERR_OPEN;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tif(size == 0)\n"
            "\t\t\tsize = e->size;\n"
            "\t\tif(size > e->size)\n"
            "\t\t{\n"
            "\t\t\tr = ARC_ERR_OFFSET;\n"
            "\t\t}\n"
            "\t\telse if(off + size > e->size)\n"
            "\t\t{\n"
            "\t\t\tr = ARC_ERR_RANGE;\n"
            "\t\t}\n"
            "\t\telse if(!dst)\n"
            "\t\t{\n"
            "\t\t\tr = size; // a size query (the 1.588+ loaders pass no buffer for one)\n"
            "\t\t}\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\tFile_Seek(&f, s->dataBase + e->offset + off);\n"
            "\t\t\tr = File_Read(&f, dst, size);\n"
            "\t\t}\n"
            "\t\tFile_Close(&f);\n"
            "\t}\n"
            "\tFile_Dtor(&f);\n"
            "\treturn r;\n"
            "}\n"
            "\n"
            "// the stored size of the entry `name`, or ARC_ERR_NOT_FOUND\n"
            "static uint32_t FileSet_SizeOf(OpenBGI_t* o, FileSet_t* s, const char* name)\n"
            "{\n"
            "\tchar buf[0x104];\n"
            "\tint i;\n"
            "\tstrcpy(buf, name);\n"
            "\tSjisStrLwr(o, buf);\n"
            "\tfor(i = 0; i < s->count; i++)\n"
            "\t\tif(strcmp(s->entries[i].name, buf) == 0)\n"
            "\t\t\treturn s->entries[i].size;\n"
            "\treturn ARC_ERR_NOT_FOUND;\n"
            "}"
        )
        new_ops = (
            "static ArcEntry_t* FileSet_FindEntry(OpenBGI_t* o, FileSet_t* s, const char* name)\n"
            "{\n"
            "\tchar buf[0x104];\n"
            "\tint32_t idx;\n"
            "\tif(s->count <= 0 || !s->entries)\n"
            "\t\treturn NULL;\n"
            "\tstrcpy(buf, name);\n"
            "\tSjisStrLwr(o, buf);\n"
            "\tif(s->hashBuckets && s->hashNext)\n"
            "\t{\n"
            "\t\tuint32_t hb = ArcHashName(buf) & s->hashMask;\n"
            "\t\tfor(idx = s->hashBuckets[hb]; idx >= 0; idx = s->hashNext[idx])\n"
            "\t\t\tif(strcmp(s->entries[idx].name, buf) == 0)\n"
            "\t\t\t\treturn &s->entries[idx];\n"
            "\t\treturn NULL;\n"
            "\t}\n"
            "\tfor(idx = 0; idx < s->count; idx++)\n"
            "\t\tif(strcmp(s->entries[idx].name, buf) == 0)\n"
            "\t\t\treturn &s->entries[idx];\n"
            "\treturn NULL;\n"
            "}\n\n"
            "static int FileSet_Contains(OpenBGI_t* o, FileSet_t* s, const char* name)\n"
            "{\n"
            "\treturn FileSet_FindEntry(o, s, name) != NULL;\n"
            "}\n\n"
            "static int FileSet_ArcNameFor(OpenBGI_t* o, FileSet_t* s, char* dst, const char* name)\n"
            "{\n"
            "\tint ok = s->vt->contains(o, s, name);\n"
            "\tif(ok && dst)\n"
            "\t\tstrcpy(dst, s->name);\n"
            "\treturn ok;\n"
            "}\n\n"
            "static uint32_t FileSet_ReadRange(OpenBGI_t* o, FileSet_t* s, void* dst, const char* name, uint32_t off, uint32_t size)\n"
            "{\n"
            "\tuint64_t pos;\n"
            "\tuint32_t got;\n"
            "\tArcEntry_t* e = FileSet_FindEntry(o, s, name);\n"
            "\tif(!e)\n"
            "\t\treturn ARC_ERR_NOT_FOUND;\n"
            "\tif(!s->dataFile.h && !File_OpenRead(o, &s->dataFile, s->name))\n"
            "\t{\n"
            "\t\tfprintf(stderr, \"openbgi-arc: File_OpenRead failed for '%s' (entry '%s')\\n\", s->name, name ? name : \"?\");\n"
            "\t\tfflush(stderr);\n"
            "\t\treturn ARC_ERR_OPEN;\n"
            "\t}\n"
            "\tArcPool_Touch(s);\n"
            "\tif(size == 0)\n"
            "\t\tsize = e->size;\n"
            "\tif(size > e->size)\n"
            "\t\treturn ARC_ERR_OFFSET;\n"
            "\tif(off + size > e->size)\n"
            "\t\treturn ARC_ERR_RANGE;\n"
            "\tif(!dst)\n"
            "\t\treturn size;\n"
            "\tpos = (uint64_t)s->dataBase + (uint64_t)e->offset + (uint64_t)off;\n"
            "\tFile_Seek(&s->dataFile, pos);\n"
            "\tgot = File_Read(&s->dataFile, dst, size);\n"
            "\tif(got != size)\n"
            "\t{\n"
            "\t\tuint64_t flen = File_Length(&s->dataFile);\n"
            "\t\tfprintf(stderr, \"openbgi-arc: cached read short (got=%u/%u, pos=%llu, flen=%llu, base=%u, eoff=%u, esz=%u) for '%s' in '%s' -> reopening\\n\", (unsigned)got, (unsigned)size, (unsigned long long)pos, (unsigned long long)flen, (unsigned)s->dataBase, (unsigned)e->offset, (unsigned)e->size, name ? name : \"?\", s->name);\n"
            "\t\tfflush(stderr);\n"
            "\t\tFile_Close(&s->dataFile);\n"
            "\t\tif(File_OpenRead(o, &s->dataFile, s->name))\n"
            "\t\t{\n"
            "\t\t\tArcPool_Touch(s);\n"
            "\t\t\tFile_Seek(&s->dataFile, pos);\n"
            "\t\t\tgot = File_Read(&s->dataFile, dst, size);\n"
            "\t\t\tif(got != size)\n"
            "\t\t\t{\n"
            "\t\t\t\tfprintf(stderr, \"openbgi-arc: reopen read STILL short (got=%u/%u, pos=%llu, flen=%llu) for '%s' in '%s'\\n\", (unsigned)got, (unsigned)size, (unsigned long long)pos, (unsigned long long)File_Length(&s->dataFile), name ? name : \"?\", s->name);\n"
            "\t\t\t\tfflush(stderr);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "\treturn got;\n"
            "}\n\n"
            "static uint32_t FileSet_SizeOf(OpenBGI_t* o, FileSet_t* s, const char* name)\n"
            "{\n"
            "\tArcEntry_t* e = FileSet_FindEntry(o, s, name);\n"
            "\treturn e ? e->size : ARC_ERR_NOT_FOUND;\n"
            "}"
        )
        if old_ops not in acs:
            raise RuntimeError("FileSet_Contains/ReadRange/SizeOf block not found in arc.c")
        acs = acs.replace(old_ops, new_ops, 1)

        old_rst = (
            "\t\ts->loaded = 0;\n"
            "\t\tBGI_Free(s->entries);\n"
            "\t\ts->entries = NULL;\n"
            "\t\treturn 0;"
        )
        new_rst = (
            "\t\ts->loaded = 0;\n"
            "\t\tArcPool_Release(s);\n"
            "\t\tFile_Close(&s->dataFile);\n"
            "\t\tBGI_Free(s->hashBuckets);\n"
            "\t\ts->hashBuckets = NULL;\n"
            "\t\tBGI_Free(s->hashNext);\n"
            "\t\ts->hashNext = NULL;\n"
            "\t\ts->hashMask = 0;\n"
            "\t\tBGI_Free(s->entries);\n"
            "\t\ts->entries = NULL;\n"
            "\t\treturn 0;"
        )
        if old_rst not in acs:
            raise RuntimeError("FileSet_Reset block not found in arc.c")
        acs = acs.replace(old_rst, new_rst, 1)
        if "#include <stdio.h>" not in acs:
            acs = "#include <stdio.h>\n" + acs
        ap.write_text(acs, encoding="utf-8")


def _build_recip24_c_array() -> str:
    vals = [0] + [((1 << 24) // r) if ((1 << 24) % r == 0) else (((1 << 24) // r) + 1) for r in range(1, 256)]
    rows = []
    for i in range(0, 256, 8):
        rows.append("\t" + ", ".join(f"0x{v:08x}u" for v in vals[i:i + 8]))
    return "static const uint32_t kRecip24[256] = {\n" + ",\n".join(rows) + "\n};\n"


def patch_blit_divfree(root: Path) -> None:
    """P2: Replace per-pixel hardware integer divisions (/ ra) and 3-channel
    loops in AlphaCopy32_To2 and Blit_ColourThroughGray with bit-exact 24-bit
    reciprocal multiplies and SWAR RGB blending."""
    recip_tbl = _build_recip24_c_array()

    bp = root / "src/gfx/blit.c"
    bs = bp.read_text(encoding="utf-8")
    if "kRecip24[256]" not in bs:
        old_ac = (
            "static void AlphaCopy32_To2(Bmp_t* dst, const Bmp_t* src)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x], dv = d[x];\n"
            "\t\t\tunsigned sa = sv >> 24, da, t, ra, fs, fd;\n"
            "\t\t\tint i, out;\n"
            "\t\t\tif(!(sv & 0xff000000u))\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\tif(sa == 0xff)\n"
            "\t\t\t{\n"
            "\t\t\t\td[x] = sv;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tda = dv >> 24;\n"
            "\t\t\tt = ((0x100 - sa) * da) >> 8; // remaining destination weight\n"
            "\t\t\tra = t + sa;                  // resulting alpha\n"
            "\t\t\tfs = (sa << 8) / ra;\n"
            "\t\t\tfd = (t << 8) / ra;\n"
            "\t\t\tout = (int)(ra << 24);\n"
            "\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t{\n"
            "\t\t\t\tunsigned sc = (sv >> i) & 0xff, dc = (dv >> i) & 0xff;\n"
            "\t\t\t\tout |= (int)(((sc * fs + dc * fd) >> 8) & 0xff) << i;\n"
            "\t\t\t}\n"
            "\t\t\td[x] = (uint32_t)out;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_ac = (
            recip_tbl + "\n"
            "static void AlphaCopy32_To2(Bmp_t* dst, const Bmp_t* src)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x], dv, sa = sv >> 24, da, t, ra, fs, fd, rb, g;\n"
            "\t\t\tuint64_t rcp;\n"
            "\t\t\tif(!sa)\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\tif(sa == 0xffu)\n"
            "\t\t\t{\n"
            "\t\t\t\td[x] = sv;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tdv = d[x];\n"
            "\t\t\tda = dv >> 24;\n"
            "\t\t\tif(!da)\n"
            "\t\t\t{\n"
            "\t\t\t\td[x] = sv;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tt = ((0x100u - sa) * da) >> 8;\n"
            "\t\t\tra = t + sa;\n"
            "\t\t\trcp = (uint64_t)kRecip24[ra];\n"
            "\t\t\tfs = (uint32_t)(((uint64_t)(sa << 8) * rcp) >> 24);\n"
            "\t\t\tfd = (uint32_t)(((uint64_t)(t << 8) * rcp) >> 24);\n"
            "\t\t\trb = ((((sv & 0x00ff00ffu) * fs + (dv & 0x00ff00ffu) * fd) >> 8) & 0x00ff00ffu);\n"
            "\t\t\tg = ((((sv >> 8) & 0xffu) * fs + ((dv >> 8) & 0xffu) * fd) & 0x0000ff00u);\n"
            "\t\t\td[x] = (ra << 24) | rb | g;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_ac not in bs:
            raise RuntimeError("AlphaCopy32_To2 not found in blit.c")
        bp.write_text(bs.replace(old_ac, new_ac, 1), encoding="utf-8")

    fp = root / "src/gfx/blit_filter.c"
    fs_txt = fp.read_text(encoding="utf-8")
    if "kRecip24[256]" not in fs_txt:
        old_ctg = (
            "\telse if(dst->mode == PM_ARGB32)\n"
            "\t{\n"
            "\t\tfor(y = 0; y < dst->h; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* g = ROW(gray, y);\n"
            "\t\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\t\tfor(x = 0; x < dst->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tunsigned sa = g[x], da, t, ra, fs, fd;\n"
            "\t\t\t\tint i, out;\n"
            "\t\t\t\tif(!sa)\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\tif(sa == 0xff)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\td[x] = (colour & 0xffffffu) | 0xff000000u;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tda = d[x] >> 24;\n"
            "\t\t\t\tt = ((0x100 - sa) * da) >> 8;\n"
            "\t\t\t\tra = t + sa;\n"
            "\t\t\t\tfs = (sa << 8) / ra;\n"
            "\t\t\t\tfd = (t << 8) / ra;\n"
            "\t\t\t\tout = (int)(ra << 24);\n"
            "\t\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tunsigned cc = (colour >> i) & 0xff, dc = (d[x] >> i) & 0xff;\n"
            "\t\t\t\t\tout |= (int)(((cc * fs + dc * fd) >> 8) & 0xff) << i;\n"
            "\t\t\t\t}\n"
            "\t\t\t\td[x] = (uint32_t)out;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}"
        )
        new_ctg = (
            "\telse if(dst->mode == PM_ARGB32)\n"
            "\t{\n"
            "\t\t" + recip_tbl.replace("\n", "\n\t\t").rstrip() + "\n"
            "\t\tuint32_t col24 = colour & 0xffffffu;\n"
            "\t\tuint32_t crb = col24 & 0x00ff00ffu;\n"
            "\t\tuint32_t cg = (col24 >> 8) & 0xffu;\n"
            "\t\tfor(y = 0; y < dst->h; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* g = ROW(gray, y);\n"
            "\t\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\t\tfor(x = 0; x < dst->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t sa = g[x], dv, da, t, ra, fs, fd, rb, gg;\n"
            "\t\t\t\tuint64_t rcp;\n"
            "\t\t\t\tif(!sa)\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\tif(sa == 0xffu)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\td[x] = col24 | 0xff000000u;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tdv = d[x];\n"
            "\t\t\t\tda = dv >> 24;\n"
            "\t\t\t\tif(!da)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\td[x] = (sa << 24) | col24;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tt = ((0x100u - sa) * da) >> 8;\n"
            "\t\t\t\tra = t + sa;\n"
            "\t\t\t\trcp = (uint64_t)kRecip24[ra];\n"
            "\t\t\t\tfs = (uint32_t)(((uint64_t)(sa << 8) * rcp) >> 24);\n"
            "\t\t\t\tfd = (uint32_t)(((uint64_t)(t << 8) * rcp) >> 24);\n"
            "\t\t\t\trb = (((crb * fs + (dv & 0x00ff00ffu) * fd) >> 8) & 0x00ff00ffu);\n"
            "\t\t\t\tgg = ((cg * fs + ((dv >> 8) & 0xffu) * fd) & 0x0000ff00u);\n"
            "\t\t\t\td[x] = (ra << 24) | rb | gg;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}"
        )
        if old_ctg not in fs_txt:
            raise RuntimeError("Blit_ColourThroughGray PM_ARGB32 branch not found in blit_filter.c")
        fp.write_text(fs_txt.replace(old_ctg, new_ctg, 1), encoding="utf-8")


def patch_parallel_compositor(root: Path) -> None:
    """P2: Expose pure ISO C99 OpenBGI_SetThreadPool API so Switch host worker
    threads on Cores 0-2 execute Compositor & Scaled-Stretch band jobs in parallel,
    guard Map_Draw lazy refresh, and set L1D-friendly band size on multi-core ARM64."""
    # 1. include/openbgi.h
    oh = root / "include/openbgi.h"
    ohs = oh.read_text(encoding="utf-8")
    if "OpenBGI_SetThreadPool" not in ohs:
        old_end = "OPENBGI_API int OpenBGI_Stop(OpenBGI_t* o);\n\n#endif // OPENBGI_H_"
        new_end = (
            "OPENBGI_API int OpenBGI_Stop(OpenBGI_t* o);\n\n"
            "typedef void (*OpenBGI_ParallelWorkerFn)(void* taskCtx);\n"
            "typedef struct OpenBGI_ThreadPool\n"
            "{\n"
            "\tuint32_t size;\n"
            "\tvoid* user;\n"
            "\tvoid (*run)(void* user, OpenBGI_ParallelWorkerFn worker, void* taskCtx, int maxThreads);\n"
            "\tvoid (*lock)(void* user);\n"
            "\tvoid (*unlock)(void* user);\n"
            "} OpenBGI_ThreadPool_t;\n"
            "OPENBGI_API void OpenBGI_SetThreadPool(OpenBGI_t* o, const OpenBGI_ThreadPool_t* pool);\n\n"
            "#endif // OPENBGI_H_"
        )
        if old_end not in ohs:
            raise RuntimeError("OpenBGI_Stop footer not found in include/openbgi.h")
        oh.write_text(ohs.replace(old_end, new_end, 1), encoding="utf-8")

    # 2. src/include/bgi/core.h
    ch = root / "src/include/bgi/core.h"
    chs = ch.read_text(encoding="utf-8")
    if "OpenBGI_ThreadPool_t threadPool;" not in chs:
        old_ch = "};\n\n#endif // BGI_CORE_H_"
        new_ch = "\tOpenBGI_ThreadPool_t threadPool;\n};\n\n#endif // BGI_CORE_H_"
        if old_ch not in chs:
            raise RuntimeError("struct OpenBGI closing brace not found in core.h")
        ch.write_text(chs.replace(old_ch, new_ch, 1), encoding="utf-8")

    # 3. src/core/openbgi.c: preserve threadPool across Engine_Renew and implement OpenBGI_SetThreadPool
    oc = root / "src/core/openbgi.c"
    ocs = oc.read_text(encoding="utf-8")
    if "OpenBGI_SetThreadPool" not in ocs:
        old_renew = "\tuint32_t lead = o->snd.out.lead;"
        new_renew = "\tuint32_t lead = o->snd.out.lead;\n\tOpenBGI_ThreadPool_t tpool = o->threadPool;"
        if old_renew not in ocs:
            raise RuntimeError("Engine_Renew lead save not found in openbgi.c")
        ocs = ocs.replace(old_renew, new_renew, 1)

        old_restore = "\to->snd.out.lead = lead;"
        new_restore = "\to->snd.out.lead = lead;\n\to->threadPool = tpool;"
        if old_restore not in ocs:
            raise RuntimeError("Engine_Renew lead restore not found in openbgi.c")
        ocs = ocs.replace(old_restore, new_restore, 1)

        setter = (
            "\nvoid OpenBGI_SetThreadPool(OpenBGI_t* o, const OpenBGI_ThreadPool_t* pool)\n"
            "{\n"
            "\tif(!o)\n"
            "\t\treturn;\n"
            "\tif(!pool || pool->size < sizeof(OpenBGI_ThreadPool_t))\n"
            "\t{\n"
            "\t\tmemset(&o->threadPool, 0, sizeof o->threadPool);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\to->threadPool = *pool;\n"
            "}\n"
        )
        ocs = ocs + setter
        oc.write_text(ocs, encoding="utf-8")

    # 4. src/include/bgi/gfx/compositor.h & src/gfx/compositor.c
    cph = root / "src/include/bgi/gfx/compositor.h"
    cphs = cph.read_text(encoding="utf-8")
    if "OpenBGI_t* owner;" not in cphs:
        old_wp = (
            "typedef struct WorkerPool\n"
            "{\n"
            "\tint threads; // the thread count the pool was made for (1: nothing to lock)\n"
            "\tPoolFn_t fn; // the job callback\n"
            "\tvoid* arg;\n"
            "\tint running; // inside WorkerPool_Run\n"
            "} WorkerPool_t;"
        )
        new_wp = (
            "typedef struct WorkerPool\n"
            "{\n"
            "\tint threads; // the thread count the pool was made for (1: nothing to lock)\n"
            "\tPoolFn_t fn; // the job callback\n"
            "\tvoid* arg;\n"
            "\tint running; // inside WorkerPool_Run\n"
            "\tOpenBGI_t* owner;\n"
            "} WorkerPool_t;"
        )
        if old_wp not in cphs:
            raise RuntimeError("WorkerPool_t not found in compositor.h")
        cph.write_text(cphs.replace(old_wp, new_wp, 1), encoding="utf-8")

    cpc = root / "src/gfx/compositor.c"
    cpcs = cpc.read_text(encoding="utf-8")
    if "WorkerPool_ThreadEntry" not in cpcs:
        old_pool = (
            "WorkerPool_t* WorkerPool_New(int threads)\n"
            "{\n"
            "\tWorkerPool_t* p = (WorkerPool_t*)BGI_Alloc(sizeof *p);\n"
            "\tp->threads = threads;\n"
            "\tp->fn = NULL;\n"
            "\tp->arg = NULL;\n"
            "\tp->running = 0;\n"
            "\treturn p;\n"
            "}\n"
            "\n"
            "void WorkerPool_Delete(WorkerPool_t* p)\n"
            "{\n"
            "\tBGI_Free(p);\n"
            "}\n"
            "\n"
            "void WorkerPool_SetCallback(WorkerPool_t* p, PoolFn_t fn, void* arg)\n"
            "{\n"
            "\tp->fn = fn;\n"
            "\tp->arg = arg;\n"
            "}\n"
            "\n"
            "/* Run the callback until it returns 0.  The original wakes its threads and\n"
            " * lets every one of them, including the caller, call fn(o, arg) until it\n"
            " * returns 0; running them one after another on this thread consumes the\n"
            " * same job queue in order and paints the same pixels, because jobs never\n"
            " * overlap.  `parallel` is only recorded in `running`. */\n"
            "void WorkerPool_Run(OpenBGI_t* o, WorkerPool_t* p, int parallel)\n"
            "{\n"
            "\tp->running = parallel;\n"
            "\tif(p->fn)\n"
            "\t\twhile(p->fn(o, p->arg))\n"
            "\t\t\t;\n"
            "\tp->running = 0;\n"
            "}\n"
            "\n"
            "// take the job-queue lock; returns whether one was taken (nothing to lock on one thread)\n"
            "int WorkerPool_Lock(WorkerPool_t* p)\n"
            "{\n"
            "\treturn p->threads > 1 && p->running;\n"
            "}\n"
            "\n"
            "void WorkerPool_Unlock(WorkerPool_t* p, int locked)\n"
            "{\n"
            "\t(void)p;\n"
            "\t(void)locked;\n"
            "}"
        )
        new_pool = (
            "#include \"bgi/core.h\"\n"
            "#include \"bgi/gfx/map.h\"\n\n"
            "WorkerPool_t* WorkerPool_New(int threads)\n"
            "{\n"
            "\tWorkerPool_t* p = (WorkerPool_t*)BGI_Alloc(sizeof *p);\n"
            "\tp->threads = threads;\n"
            "\tp->fn = NULL;\n"
            "\tp->arg = NULL;\n"
            "\tp->running = 0;\n"
            "\tp->owner = NULL;\n"
            "\treturn p;\n"
            "}\n"
            "\n"
            "void WorkerPool_Delete(WorkerPool_t* p)\n"
            "{\n"
            "\tBGI_Free(p);\n"
            "}\n"
            "\n"
            "void WorkerPool_SetCallback(WorkerPool_t* p, PoolFn_t fn, void* arg)\n"
            "{\n"
            "\tp->fn = fn;\n"
            "\tp->arg = arg;\n"
            "}\n"
            "\n"
            "typedef struct WorkerTaskCtx\n"
            "{\n"
            "\tOpenBGI_t* o;\n"
            "\tWorkerPool_t* p;\n"
            "} WorkerTaskCtx_t;\n"
            "\n"
            "static void WorkerPool_ThreadEntry(void* ctx)\n"
            "{\n"
            "\tWorkerTaskCtx_t* t = (WorkerTaskCtx_t*)ctx;\n"
            "\twhile(t->p->fn(t->o, t->p->arg))\n"
            "\t\t;\n"
            "}\n"
            "\n"
            "void WorkerPool_Run(OpenBGI_t* o, WorkerPool_t* p, int parallel)\n"
            "{\n"
            "\tif(!p->fn)\n"
            "\t\treturn;\n"
            "\tp->owner = o;\n"
            "\tif(parallel && p->threads > 1 && o && o->threadPool.run && o->threadPool.lock && o->threadPool.unlock)\n"
            "\t{\n"
            "\t\tWorkerTaskCtx_t ctx;\n"
            "\t\tctx.o = o;\n"
            "\t\tctx.p = p;\n"
            "\t\tp->running = 1;\n"
            "\t\to->threadPool.run(o->threadPool.user, WorkerPool_ThreadEntry, &ctx, p->threads);\n"
            "\t\tp->running = 0;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tp->running = 0;\n"
            "\t\twhile(p->fn(o, p->arg))\n"
            "\t\t\t;\n"
            "\t}\n"
            "}\n"
            "\n"
            "int WorkerPool_Lock(WorkerPool_t* p)\n"
            "{\n"
            "\tif(p && p->threads > 1 && p->running && p->owner && p->owner->threadPool.lock)\n"
            "\t{\n"
            "\t\tp->owner->threadPool.lock(p->owner->threadPool.user);\n"
            "\t\treturn 1;\n"
            "\t}\n"
            "\treturn 0;\n"
            "}\n"
            "\n"
            "void WorkerPool_Unlock(WorkerPool_t* p, int locked)\n"
            "{\n"
            "\tif(locked && p && p->owner && p->owner->threadPool.unlock)\n"
            "\t\tp->owner->threadPool.unlock(p->owner->threadPool.user);\n"
            "}"
        )
        if old_pool not in cpcs:
            raise RuntimeError("WorkerPool functions not found in compositor.c")
        cpcs = cpcs.replace(old_pool, new_pool, 1)

        old_rj = (
            "static void Compositor_RunJobs(OpenBGI_t* o, Compositor_t* c, int parallel)\n"
            "{\n"
            "\tWorkerPool_SetCallback(c->pool, Compositor_Worker, c);\n"
            "\tWorkerPool_Run(o, c->pool, parallel);\n"
            "\tWorkerPool_SetCallback(c->pool, NULL, NULL);\n"
            "}"
        )
        new_rj = (
            "static void Compositor_RunJobs(OpenBGI_t* o, Compositor_t* c, int parallel)\n"
            "{\n"
            "\tObjNode_t* n;\n"
            "\tfor(n = c->objects; n; n = n->next)\n"
            "\t\tif(n->obj->classOrder == 1 && ((Map_t*)n->obj)->dirty)\n"
            "\t\t\tMap_Refresh(o, (Map_t*)n->obj);\n"
            "\tWorkerPool_SetCallback(c->pool, Compositor_Worker, c);\n"
            "\tWorkerPool_Run(o, c->pool, parallel && c->jobCount > 1);\n"
            "\tWorkerPool_SetCallback(c->pool, NULL, NULL);\n"
            "}"
        )
        if old_rj not in cpcs:
            raise RuntimeError("Compositor_RunJobs not found in compositor.c")
        cpcs = cpcs.replace(old_rj, new_rj, 1)
        cpc.write_text(cpcs, encoding="utf-8")

    # 5. src/gfx/map.c: atomic fast-path + WorkerPool_Lock fallback around lazy Map_Refresh
    mp = root / "src/gfx/map.c"
    mps = mp.read_text(encoding="utf-8")
    if "WorkerPool_Lock(o->gfx.workerPool)" not in mps:
        old_md = "\tif(m->dirty)\n\t\tMap_Refresh(o, m);"
        new_md = (
            "#if defined(__GNUC__)\n"
            "\tif(__atomic_load_n(&m->dirty, __ATOMIC_ACQUIRE))\n"
            "#else\n"
            "\tif(m->dirty)\n"
            "#endif\n"
            "\t{\n"
            "\t\tint locked = WorkerPool_Lock(o->gfx.workerPool);\n"
            "\t\tif(m->dirty)\n"
            "\t\t\tMap_Refresh(o, m);\n"
            "\t\tWorkerPool_Unlock(o->gfx.workerPool, locked);\n"
            "\t}"
        )
        if old_md not in mps:
            raise RuntimeError("Map_Draw dirty check not found in map.c")
        mps = mps.replace(old_md, new_md, 1)
        mps = mps.replace(
            "\t\tm->dirty = 0;\n\t\treturn 0;",
            "#if defined(__GNUC__)\n\t\t__atomic_store_n(&m->dirty, 0, __ATOMIC_RELEASE);\n#else\n\t\tm->dirty = 0;\n#endif\n\t\treturn 0;",
            1,
        )
        mps = mps.replace(
            "\tm->dirty = 0;\n\treturn 1;",
            "#if defined(__GNUC__)\n\t__atomic_store_n(&m->dirty, 0, __ATOMIC_RELEASE);\n#else\n\tm->dirty = 0;\n#endif\n\treturn 1;",
            1,
        )
        mp.write_text(mps, encoding="utf-8")

    # 6. src/sys/engine.c: choose L1D-friendly band size (19,200 px = 800x24) on multi-core non-x86
    ep = root / "src/sys/engine.c"
    eps = ep.read_text(encoding="utf-8")
    if "band == 0xffffffffu && cpus > 1" not in eps:
        old_ec = "\tGfx_Create(o, band, cpus); // o->gfx.gfx, o->gfx.bmpMgr"
        new_ec = (
            "\tif(band == 0xffffffffu && cpus > 1)\n"
            "\t\tband = 0x4b00u; /* 19,200 px (~800x24): fits 32 KB L1D & balances 3 Switch cores */\n"
            "\tGfx_Create(o, band, cpus); // o->gfx.gfx, o->gfx.bmpMgr"
        )
        if old_ec not in eps:
            raise RuntimeError("Gfx_Create call not found in engine.c")
        ep.write_text(eps.replace(old_ec, new_ec, 1), encoding="utf-8")


def patch_engine_detect(root: Path) -> None:
    p = root / "src/sys/engine.c"
    s = p.read_text(encoding="utf-8")
    if "loose %s narrowed by %s" in s:
        return
    old = (
        "\telse if(Detect_Game(o, &set, isForced || o->engine.optPreview ? NULL : stderr, \"openbgi: \", &r) != DETECT_NONE && !isForced)\n"
        "\t{\n"
        "\t\tif(Engine_SelectProfile(o, r.profile))"
    )
    new = (
        "\telse if(Detect_Game(o, &set, isForced || o->engine.optPreview ? NULL : stderr, \"openbgi: \", &r) != DETECT_NONE && !isForced)\n"
        "\t{\n"
        "\t\tif(r.how == DETECT_OPCODES && strcmp(arc, \".\") != 0 && Dir_Exists(o, o->files.baseDir, file))\n"
        "\t\t{\n"
        "\t\t\tchar arcPath[0x208];\n"
        "\t\t\tuint8_t* abuf = (uint8_t*)BGI_Alloc(LoadFile_BufferSize(o));\n"
        "\t\t\tuint32_t an;\n"
        "\t\t\tPathJoin(arcPath, o->files.baseDir, arc);\n"
        "\t\t\tan = Arc_Read(o, abuf, arcPath, file);\n"
        "\t\t\tif(an < 0x80000000u && an > 0)\n"
        "\t\t\t{\n"
        "\t\t\t\tDetectSet_t aset;\n"
        "\t\t\t\tDetectResult_t ar;\n"
        "\t\t\t\tDetectSet_Init(&aset);\n"
        "\t\t\t\tDetectSet_Add(o, &aset, file, abuf, an, 1);\n"
        "\t\t\t\tEngine_AddSysprg(o, &aset);\n"
        "\t\t\t\tif(Detect_Game(o, &aset, NULL, \"\", &ar) != DETECT_NONE &&\n"
        "\t\t\t\t\t(ar.how != DETECT_OPCODES || ar.gen > r.gen) &&\n"
        "\t\t\t\t\t(r.fitLast == GEN_COUNT || ar.gen <= r.fitLast))\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tif(!o->engine.optPreview)\n"
        "\t\t\t\t\t\tfprintf(stderr, \"openbgi: loose %s narrowed by %s -> profile %s\\n\", file, arc, ar.profile);\n"
        "\t\t\t\t\tstrcpy(r.profile, ar.profile);\n"
        "\t\t\t\t\tr.gen = ar.gen;\n"
        "\t\t\t\t\tif(!r.product[0] && ar.product[0])\n"
        "\t\t\t\t\t\tstrcpy(r.product, ar.product);\n"
        "\t\t\t\t\tif(r.entry < 0 && ar.entry >= 0)\n"
        "\t\t\t\t\t\tr.entry = ar.entry;\n"
        "\t\t\t\t}\n"
        "\t\t\t\tDetectSet_Free(&aset);\n"
        "\t\t\t}\n"
        "\t\t\tBGI_Free(abuf);\n"
        "\t\t}\n"
        "\t\tif(Engine_SelectProfile(o, r.profile))"
    )
    if old not in s:
        raise RuntimeError("Detect_Game block not found in engine.c")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")


def patch_ops_sys_c(root: Path) -> None:
    p = root / "src/vm/ops_sys.c"
    s = p.read_text(encoding="utf-8")
    if "/* GFree(0) no-op */" in s:
        return
    old = (
        "static int Opcode_Sys_Gfree(OpenBGI_t* o, Thread_t* t) // 80 21: p → ok\n"
        "{\n"
        "\tuint32_t p = Thread_Pop(t);\n"
        "\tint ok = GFree(o, p);\n"
        "\tif(!ok)\n"
        "\t\tSYS_ERROR(o, t, MSG_GFREE_BAD_ADDRESS, p);\n"
        "\tThread_Push(t, (uint32_t)ok);\n"
        "\treturn 0;\n"
        "}"
    )
    new = (
        "static int Opcode_Sys_Gfree(OpenBGI_t* o, Thread_t* t) // 80 21: p → ok\n"
        "{\n"
        "\tuint32_t p = Thread_Pop(t);\n"
        "\tint ok;\n"
        "\tif(p == 0) /* GFree(0) no-op */\n"
        "\t{\n"
        "\t\tThread_Push(t, 0);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tok = GFree(o, p);\n"
        "\tif(!ok)\n"
        "\t\tSYS_ERROR(o, t, MSG_GFREE_BAD_ADDRESS, p);\n"
        "\tThread_Push(t, (uint32_t)ok);\n"
        "\treturn 0;\n"
        "}"
    )
    if old not in s:
        raise RuntimeError("Opcode_Sys_Gfree not found in ops_sys.c")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")


def patch_openbgi_makefile(root: Path) -> None:
    """P2: Expand HOT_OPT (-O3) in OpenBGI Makefile to cover all blitters,
    text/font rasterisers, image codecs (CBG/CBG2/DSC), ops_gfx2, and audio."""
    mp = root / "Makefile"
    ms = mp.read_text(encoding="utf-8")
    old_hot = "HOT_OPT = $(if $(filter %/gfx/blit.o %/gfx/blit_modes.o %/gfx/blit_xform.o,$@),$(PRESENT_OPT))"
    new_hot = (
        "HOT_OPT = $(if $(filter %/gfx/blit.o %/gfx/blit_modes.o %/gfx/blit_xform.o "
        "%/gfx/blit_filter.o %/gfx/blit_displace.o %/gfx/blit_ripple.o %/gfx/blit_rotate.o %/gfx/blit_scale.o "
        "%/gfx/font.o %/gfx/compositor.o %/gfx/mgr/frame.o %/gfx/text/layout_common.o %/vm/ops_gfx2.o "
        "%/base/cbg.o %/base/cbg2.o %/core/dsc.o %/fs/loadfile.o %/wait/wait_load.o %/sys/screen.o "
        "%/snd/wm/voice.o %/snd/bw/pcm.o %/snd/bw/vorbis.o,$@),$(PRESENT_OPT))"
    )
    if new_hot not in ms:
        if old_hot not in ms:
            raise RuntimeError("HOT_OPT line not found in OpenBGI Makefile")
        ms = ms.replace(old_hot, new_hot, 1)

    old_stb = "\t$(CC) $(CORE_CFLAGS) -w -c -o $@ $<"
    new_stb = "\t$(CC) $(CORE_CFLAGS) $(PRESENT_OPT) -w -c -o $@ $<"
    if new_stb not in ms and old_stb in ms:
        ms = ms.replace(old_stb, new_stb, 1)
    mp.write_text(ms, encoding="utf-8")


def patch_v15_loader_and_codecs(root: Path) -> None:
    """V15: Persistent 64 MB WaitLoader & raw-archive staging buffers, 9-bit LUT +
    64-bit reservoir Huffman decoding in cbg.c / cbg2.c, 4-channel SWAR CbgUnfilter,
    static const fixed-point chroma + clamp LUTs, direct 32-bit CBG2 output, and
    multi-core parallel 8-pixel band decoding across Switch worker threads."""
    import struct as _st

    def _f32(v: float) -> float:
        return _st.unpack("f", _st.pack("f", v))[0]

    # 1. src/include/bgi/core.h: add o->perf persistent staging & scratch buffers
    ch = root / "src/include/bgi/core.h"
    chs = ch.read_text(encoding="utf-8")
    if "loaderBuf[2];" not in chs:
        old_ch = "\tOpenBGI_ThreadPool_t threadPool;\n};\n\n#endif // BGI_CORE_H_"
        new_ch = (
            "\tOpenBGI_ThreadPool_t threadPool;\n"
            "\tstruct\n"
            "\t{\n"
            "\t\tuint8_t* loaderBuf[2];\n"
            "\t\tuint32_t loaderBufCap[2];\n"
            "\t\tint loaderBufInUse[2];\n"
            "\t\tuint8_t* rawLoadBuf;\n"
            "\t\tsize_t rawLoadCap;\n"
            "\t\tint rawLoadInUse;\n"
            "\t\tuint8_t* dilateAlpha;\n"
            "\t\tsize_t dilateAlphaCap;\n"
            "\t\tuint8_t* dilatePad;\n"
            "\t\tsize_t dilatePadCap;\n"
            "\t\tuint32_t* dilateScratch;\n"
            "\t\tsize_t dilateScratchCap;\n"
            "\t\tuint8_t* dilateRowInk;\n"
            "\t\tsize_t dilateRowInkCap;\n"
            "\t} perf;\n"
            "};\n\n#endif // BGI_CORE_H_"
        )
        if old_ch not in chs:
            raise RuntimeError("threadPool field not found in core.h")
        ch.write_text(chs.replace(old_ch, new_ch, 1), encoding="utf-8")

    # 2. src/core/openbgi.c: free o->perf buffers cleanly in FreeRest (covers Engine_Renew & OpenBGI_Delete)
    oc = root / "src/core/openbgi.c"
    ocs = oc.read_text(encoding="utf-8")
    if "o->perf.loaderBuf[0]" not in ocs:
        old_fr = "\tFs_Unmount(o);        // a game's zip\n}"
        new_fr = (
            "\tFs_Unmount(o);        // a game's zip\n"
            "\tBGI_Free(o->perf.loaderBuf[0]);\n"
            "\tBGI_Free(o->perf.loaderBuf[1]);\n"
            "\tBGI_Free(o->perf.rawLoadBuf);\n"
            "\tBGI_Free(o->perf.dilateAlpha);\n"
            "\tBGI_Free(o->perf.dilatePad);\n"
            "\tBGI_Free(o->perf.dilateScratch);\n"
            "\tBGI_Free(o->perf.dilateRowInk);\n"
            "\tmemset(&o->perf, 0, sizeof o->perf);\n"
            "}"
        )
        if old_fr not in ocs:
            raise RuntimeError("FreeRest tail not found in openbgi.c")
        oc.write_text(ocs.replace(old_fr, new_fr, 1), encoding="utf-8")

    # 3. src/wait/wait_load.c: pool 64 MB WaitLoader buffers instead of per-asset malloc/free
    wl = root / "src/wait/wait_load.c"
    wls = wl.read_text(encoding="utf-8")
    if "int poolSlot;" not in wls:
        old_struct = "\tint useCache;     // the file cache is consulted / fed\n\tint cacheHit;     // the lookup succeeded (nothing was queued)\n} WaitLoader_t;"
        new_struct = (
            "\tint useCache;     // the file cache is consulted / fed\n"
            "\tint cacheHit;     // the lookup succeeded (nothing was queued)\n"
            "\tint poolSlot;     // 0..1 when borrowed from o->perf.loaderBuf, -1 when heap-owned\n"
            "} WaitLoader_t;"
        )
        if old_struct not in wls:
            raise RuntimeError("WaitLoader_t not found in wait_load.c")
        wls = wls.replace(old_struct, new_struct, 1)

        old_ctor = (
            "\tWaitCounted_Ctor(o, &w->w, t);\n"
            "\tif(!name)\n"
            "\t{\n"
            "\t\tw->buf = NULL;\n"
            "\t\tScriptError(o, MSG_LOAD_NULL_NAME, t);\n"
            "\t}"
        )
        new_ctor = (
            "\tWaitCounted_Ctor(o, &w->w, t);\n"
            "\tw->poolSlot = -1;\n"
            "\tif(!name)\n"
            "\t{\n"
            "\t\tw->buf = NULL;\n"
            "\t\tScriptError(o, MSG_LOAD_NULL_NAME, t);\n"
            "\t}"
        )
        if old_ctor not in wls:
            raise RuntimeError("WaitLoader_Ctor head not found in wait_load.c")
        wls = wls.replace(old_ctor, new_ctor, 1)

        old_alloc = "\tw->buf = (uint8_t*)BGI_Alloc(LoadFile_BufferSize(o));"
        new_alloc = (
            "\t{\n"
            "\t\tuint32_t need = LoadFile_BufferSize(o);\n"
            "\t\tint s;\n"
            "\t\tw->buf = NULL;\n"
            "\t\tfor(s = 0; s < 2; s++)\n"
            "\t\t{\n"
            "\t\t\tif(!o->perf.loaderBufInUse[s])\n"
            "\t\t\t{\n"
            "\t\t\t\tif(o->perf.loaderBufCap[s] < need)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tBGI_Free(o->perf.loaderBuf[s]);\n"
            "\t\t\t\t\to->perf.loaderBuf[s] = (uint8_t*)BGI_Alloc(need);\n"
            "\t\t\t\t\to->perf.loaderBufCap[s] = o->perf.loaderBuf[s] ? need : 0;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif(o->perf.loaderBuf[s])\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\to->perf.loaderBufInUse[s] = 1;\n"
            "\t\t\t\t\tw->poolSlot = s;\n"
            "\t\t\t\t\tw->buf = o->perf.loaderBuf[s];\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tif(!w->buf)\n"
            "\t\t\tw->buf = (uint8_t*)BGI_Alloc(need);\n"
            "\t}"
        )
        if old_alloc not in wls:
            raise RuntimeError("WaitLoader_Ctor BGI_Alloc not found in wait_load.c")
        wls = wls.replace(old_alloc, new_alloc, 1)

        old_dtor = (
            "static void WaitLoader_Dtor(OpenBGI_t* o, WaitLoader_t* w)\n"
            "{\n"
            "\tLoader_Cancel(o, &w->status); // a job still waiting for its disc\n"
            "\tBGI_Free(w->buf);\n"
            "\tWaitCount_Dec(o);\n"
            "\tWaitCounted_Dtor(o, &w->w);\n"
            "}"
        )
        new_dtor = (
            "static void WaitLoader_Dtor(OpenBGI_t* o, WaitLoader_t* w)\n"
            "{\n"
            "\tLoader_Cancel(o, &w->status); // a job still waiting for its disc\n"
            "\tif(w->poolSlot >= 0 && w->poolSlot < 2)\n"
            "\t{\n"
            "\t\tif(w->buf != o->perf.loaderBuf[w->poolSlot])\n"
            "\t\t{\n"
            "\t\t\to->perf.loaderBuf[w->poolSlot] = NULL;\n"
            "\t\t\to->perf.loaderBufCap[w->poolSlot] = 0;\n"
            "\t\t}\n"
            "\t\to->perf.loaderBufInUse[w->poolSlot] = 0;\n"
            "\t\tw->poolSlot = -1;\n"
            "\t\tw->buf = NULL;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tBGI_Free(w->buf);\n"
            "\t\tw->buf = NULL;\n"
            "\t}\n"
            "\tWaitCount_Dec(o);\n"
            "\tWaitCounted_Dtor(o, &w->w);\n"
            "}"
        )
        if old_dtor not in wls:
            raise RuntimeError("WaitLoader_Dtor not found in wait_load.c")
        wls = wls.replace(old_dtor, new_dtor, 1)
        wl.write_text(wls, encoding="utf-8")

    # 4. src/include/bgi/codec.h: parallel & sized CompressedBG entry points (base-safe, no engine headers)
    cdh = root / "src/include/bgi/codec.h"
    cdhs = cdh.read_text(encoding="utf-8")
    if "BGI_CbgDecodeSizedParallel" not in cdhs:
        old_cdh = "uint32_t BGI_CbgDecode(const void* src, void* dst);"
        new_cdh = (
            "typedef void (*BgiCodecWorkerFn_t)(void* taskCtx);\n"
            "typedef void (*BgiCodecParallelRun_t)(void* poolUser, BgiCodecWorkerFn_t worker, void* taskCtx, int maxThreads);\n"
            "int Cbg2_FrameParallel(const uint8_t* stream, uint32_t len, const uint8_t* quant, uint32_t w, uint32_t h, int alpha, uint8_t* buf,\n"
            "\tBgiCodecParallelRun_t parallelRun, void* poolUser, int maxThreads);\n"
            "uint32_t Cbg2_DecodeSizedParallel(const void* src, uint32_t srcSize, void* dst,\n"
            "\tBgiCodecParallelRun_t parallelRun, void* poolUser, int maxThreads);\n"
            "uint32_t BGI_CbgDecodeSizedParallel(const void* src, uint32_t srcSize, void* dst,\n"
            "\tBgiCodecParallelRun_t parallelRun, void* poolUser, int maxThreads);\n"
            "uint32_t BGI_CbgDecode(const void* src, void* dst);"
        )
        if old_cdh not in cdhs:
            raise RuntimeError("BGI_CbgDecode declaration not found in codec.h")
        cdh.write_text(cdhs.replace(old_cdh, new_cdh, 1), encoding="utf-8")

    # 5. src/base/cbg.c: 9-bit LUT + 64-bit reservoir Huffman + 4-channel SWAR CbgUnfilter
    cbg = root / "src/base/cbg.c"
    cbgs = cbg.read_text(encoding="utf-8")
    if "/* V15 9-bit LUT CbgHuffDecode */" not in cbgs:
        old_huff = (
            "static void CbgHuffDecode(uint8_t* dst, const uint8_t* src, const CbgNode_t* nodes,\n"
            "\tuint32_t root, uint32_t count)\n"
            "{\n"
            "\tuint8_t mask = 0x80;\n"
            "\tuint32_t i;\n"
            "\tfor(i = 0; i < count; i++)\n"
            "\t{\n"
            "\t\tuint32_t node = root;\n"
            "\t\twhile(nodes[node].isParent == 1)\n"
            "\t\t{\n"
            "\t\t\tuint32_t bit = (*src & mask) ? 1 : 0;\n"
            "\t\t\tnode = bit ? nodes[node].right : nodes[node].left;\n"
            "\t\t\tmask >>= 1;\n"
            "\t\t\tif(mask == 0)\n"
            "\t\t\t{\n"
            "\t\t\t\tsrc++;\n"
            "\t\t\t\tmask = 0x80;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tdst[i] = (uint8_t)node;\n"
            "\t}\n"
            "}"
        )
        new_huff = (
            "/* V15 9-bit LUT CbgHuffDecode */\n"
            "typedef struct CbgLut9\n"
            "{\n"
            "\tuint16_t val;\n"
            "\tuint8_t bits;\n"
            "\tuint8_t leaf;\n"
            "} CbgLut9_t;\n"
            "\n"
            "static void CbgBuildLut9(CbgLut9_t lut[512], const CbgNode_t* nodes, uint32_t root)\n"
            "{\n"
            "\tstruct { uint32_t node; uint32_t code; uint8_t depth; } stk[512];\n"
            "\tint sp = 0;\n"
            "\tstk[sp].node = root;\n"
            "\tstk[sp].code = 0;\n"
            "\tstk[sp].depth = 0;\n"
            "\tsp++;\n"
            "\twhile(sp > 0)\n"
            "\t{\n"
            "\t\tuint32_t nd, code;\n"
            "\t\tuint8_t depth;\n"
            "\t\tsp--;\n"
            "\t\tnd = stk[sp].node;\n"
            "\t\tcode = stk[sp].code;\n"
            "\t\tdepth = stk[sp].depth;\n"
            "\t\tif(nd == 0xffffffffu || nodes[nd].isParent == 0)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sh = (uint32_t)(9 - depth), n = 1u << sh, base = code << sh, k;\n"
            "\t\t\tuint16_t sym = (uint16_t)(nd == 0xffffffffu ? 0 : nd);\n"
            "\t\t\tfor(k = 0; k < n; k++)\n"
            "\t\t\t{\n"
            "\t\t\t\tlut[base + k].val = sym;\n"
            "\t\t\t\tlut[base + k].bits = depth;\n"
            "\t\t\t\tlut[base + k].leaf = 1;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\telse if(depth == 9)\n"
            "\t\t{\n"
            "\t\t\tlut[code].val = (uint16_t)nd;\n"
            "\t\t\tlut[code].bits = 9;\n"
            "\t\t\tlut[code].leaf = 0;\n"
            "\t\t}\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\tstk[sp].node = nodes[nd].right;\n"
            "\t\t\tstk[sp].code = (code << 1) | 1u;\n"
            "\t\t\tstk[sp].depth = (uint8_t)(depth + 1);\n"
            "\t\t\tsp++;\n"
            "\t\t\tstk[sp].node = nodes[nd].left;\n"
            "\t\t\tstk[sp].code = code << 1;\n"
            "\t\t\tstk[sp].depth = (uint8_t)(depth + 1);\n"
            "\t\t\tsp++;\n"
            "\t\t}\n"
            "\t}\n"
            "}\n"
            "\n"
            "static void CbgHuffDecode(uint8_t* dst, const uint8_t* src, const CbgNode_t* nodes,\n"
            "\tuint32_t root, uint32_t count)\n"
            "{\n"
            "\tCbgLut9_t lut[512];\n"
            "\tuint64_t bitbuf = 0;\n"
            "\tuint32_t nbits = 0, i = 0;\n"
            "\tif(count == 0)\n"
            "\t\treturn;\n"
            "\tif((int)root < 0)\n"
            "\t{\n"
            "\t\tmemset(dst, 0, count);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tif(nodes[root].isParent == 0)\n"
            "\t{\n"
            "\t\tmemset(dst, (uint8_t)root, count);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tCbgBuildLut9(lut, nodes, root);\n"
            "\twhile(i + 24 < count)\n"
            "\t{\n"
            "\t\tCbgLut9_t e;\n"
            "\t\tuint32_t node;\n"
            "\t\twhile(nbits <= 56 && (count - i) > nbits + 8)\n"
            "\t\t{\n"
            "\t\t\tbitbuf |= (uint64_t)(*src++) << (56 - nbits);\n"
            "\t\t\tnbits += 8;\n"
            "\t\t}\n"
            "\t\tif(nbits < 9)\n"
            "\t\t\tbreak;\n"
            "\t\te = lut[bitbuf >> 55];\n"
            "\t\tbitbuf <<= e.bits;\n"
            "\t\tnbits -= e.bits;\n"
            "\t\tif(e.leaf)\n"
            "\t\t{\n"
            "\t\t\tdst[i++] = (uint8_t)e.val;\n"
            "\t\t\tcontinue;\n"
            "\t\t}\n"
            "\t\tnode = e.val;\n"
            "\t\twhile(nodes[node].isParent == 1)\n"
            "\t\t{\n"
            "\t\t\tuint32_t bit;\n"
            "\t\t\tif(nbits == 0)\n"
            "\t\t\t{\n"
            "\t\t\t\tbitbuf = (uint64_t)(*src++) << 56;\n"
            "\t\t\t\tnbits = 8;\n"
            "\t\t\t}\n"
            "\t\t\tbit = (uint32_t)(bitbuf >> 63);\n"
            "\t\t\tbitbuf <<= 1;\n"
            "\t\t\tnbits--;\n"
            "\t\t\tnode = bit ? nodes[node].right : nodes[node].left;\n"
            "\t\t}\n"
            "\t\tdst[i++] = (uint8_t)node;\n"
            "\t}\n"
            "\tfor(; i < count; i++)\n"
            "\t{\n"
            "\t\tuint32_t node = root;\n"
            "\t\twhile(nodes[node].isParent == 1)\n"
            "\t\t{\n"
            "\t\t\tuint32_t bit;\n"
            "\t\t\tif(nbits == 0)\n"
            "\t\t\t{\n"
            "\t\t\t\tbitbuf = (uint64_t)(*src++) << 56;\n"
            "\t\t\t\tnbits = 8;\n"
            "\t\t\t}\n"
            "\t\t\tbit = (uint32_t)(bitbuf >> 63);\n"
            "\t\t\tbitbuf <<= 1;\n"
            "\t\t\tnbits--;\n"
            "\t\t\tnode = bit ? nodes[node].right : nodes[node].left;\n"
            "\t\t}\n"
            "\t\tdst[i] = (uint8_t)node;\n"
            "\t}\n"
            "}"
        )
        if old_huff not in cbgs:
            raise RuntimeError("CbgHuffDecode not found in cbg.c")
        cbgs = cbgs.replace(old_huff, new_huff, 1)

        old_unf = (
            "static void CbgUnfilter(uint8_t* pix, const RawImageHeader_t* h)\n"
            "{\n"
            "\tuint32_t w = h->width, hgt = h->height;\n"
            "\tuint32_t bpp = (h->bpp & 0xffff) >> 3; // bytes per pixel\n"
            "\tuint32_t stride = w * bpp;\n"
            "\tuint32_t x, y, c;\n"
            "\n"
            "\tfor(y = 0; y < hgt; y++)\n"
            "\t{\n"
            "\t\tuint8_t* row = pix + y * stride;\n"
            "\t\tfor(x = 0; x < w; x++)\n"
            "\t\t{\n"
            "\t\t\tfor(c = 0; c < bpp; c++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint8_t* d = row + x * bpp + c;\n"
            "\t\t\t\t// a neighbour is read only where it exists: the original forms the\n"
            "\t\t\t\t// index of a missing one with a 32-bit wrap-around, which would be an\n"
            "\t\t\t\t// out-of-bounds read with 64-bit pointers\n"
            "\t\t\t\tint up = y ? *(d - stride) : -1;\n"
            "\t\t\t\tint left = x ? *(d - bpp) : -1;\n"
            "\t\t\t\tint pred;\n"
            "\t\t\t\tif(up >= 0)\n"
            "\t\t\t\t\tpred = left >= 0 ? (left + up) >> 1 : up;\n"
            "\t\t\t\telse\n"
            "\t\t\t\t\tpred = left >= 0 ? left : 0;\n"
            "\t\t\t\t*d = (uint8_t)(*d + pred);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_unf = (
            "static void CbgUnfilter(uint8_t* pix, const RawImageHeader_t* h)\n"
            "{\n"
            "\tuint32_t w = h->width, hgt = h->height;\n"
            "\tuint32_t bpp = (h->bpp & 0xffff) >> 3;\n"
            "\tuint32_t stride = w * bpp;\n"
            "\tuint32_t x, y, c;\n"
            "\tif(w == 0 || hgt == 0 || bpp == 0)\n"
            "\t\treturn;\n"
            "\t/* Row 0: left neighbour only */\n"
            "\tfor(x = 1; x < w; x++)\n"
            "\t{\n"
            "\t\tuint8_t* d = pix + x * bpp;\n"
            "\t\tfor(c = 0; c < bpp; c++)\n"
            "\t\t\td[c] = (uint8_t)(d[c] + (d - bpp)[c]);\n"
            "\t}\n"
            "\tif(bpp == 4)\n"
            "\t{\n"
            "\t\t/* Branchless 4-channel SWAR delta unfilter for 32-bit images */\n"
            "\t\tfor(y = 1; y < hgt; y++)\n"
            "\t\t{\n"
            "\t\t\tuint8_t* row = pix + (size_t)y * stride;\n"
            "\t\t\tconst uint8_t* prev = row - stride;\n"
            "\t\t\tuint32_t left, up, avg, delta;\n"
            "\t\t\trow[0] = (uint8_t)(row[0] + prev[0]);\n"
            "\t\t\trow[1] = (uint8_t)(row[1] + prev[1]);\n"
            "\t\t\trow[2] = (uint8_t)(row[2] + prev[2]);\n"
            "\t\t\trow[3] = (uint8_t)(row[3] + prev[3]);\n"
            "\t\t\tmemcpy(&left, row, 4);\n"
            "\t\t\tfor(x = 1; x < w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint8_t* d = row + x * 4;\n"
            "\t\t\t\tmemcpy(&up, prev + x * 4, 4);\n"
            "\t\t\t\tmemcpy(&delta, d, 4);\n"
            "\t\t\t\tavg = (left & up) + (((left ^ up) & 0xfefefefeu) >> 1);\n"
            "\t\t\t\tleft = ((delta & 0x7f7f7f7fu) + (avg & 0x7f7f7f7fu)) ^ ((delta ^ avg) & 0x80808080u);\n"
            "\t\t\t\tmemcpy(d, &left, 4);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tfor(y = 1; y < hgt; y++)\n"
            "\t{\n"
            "\t\tuint8_t* row = pix + (size_t)y * stride;\n"
            "\t\tconst uint8_t* prev = row - stride;\n"
            "\t\tfor(c = 0; c < bpp; c++)\n"
            "\t\t\trow[c] = (uint8_t)(row[c] + prev[c]);\n"
            "\t\tfor(x = 1; x < w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint8_t* d = row + x * bpp;\n"
            "\t\t\tconst uint8_t* u = prev + x * bpp;\n"
            "\t\t\tfor(c = 0; c < bpp; c++)\n"
            "\t\t\t\td[c] = (uint8_t)(d[c] + (((int)(d - bpp)[c] + (int)u[c]) >> 1));\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_unf not in cbgs:
            raise RuntimeError("CbgUnfilter not found in cbg.c")
        cbgs = cbgs.replace(old_unf, new_unf, 1)

        old_entry = (
            "uint32_t BGI_CbgDecode(const void* src, void* dst)\n"
            "{\n"
            "\tconst CbgHeader_t* h = (const CbgHeader_t*)src;\n"
            "\tconst uint8_t* s = (const uint8_t*)src;\n"
            "\tuint8_t* d = (uint8_t*)dst;\n"
            "\tuint8_t *table, *inter;\n"
            "\tuint32_t weights[256];\n"
            "\tCbgNode_t* nodes;\n"
            "\tint root;\n"
            "\n"
            "\tif(!BGI_IsCbg(src))\n"
            "\t\treturn 0x80000003u;\n"
            "\tif(h->version == 2)\n"
            "\t\treturn Cbg2_Decode(src, dst);"
        )
        new_entry = (
            "uint32_t BGI_CbgDecodeSizedParallel(const void* src, uint32_t srcSize, void* dst,\n"
            "\tBgiCodecParallelRun_t parallelRun, void* poolUser, int maxThreads)\n"
            "{\n"
            "\tconst CbgHeader_t* h = (const CbgHeader_t*)src;\n"
            "\tconst uint8_t* s = (const uint8_t*)src;\n"
            "\tuint8_t* d = (uint8_t*)dst;\n"
            "\tuint8_t *table, *inter;\n"
            "\tuint32_t weights[256];\n"
            "\tCbgNode_t* nodes;\n"
            "\tint root;\n"
            "\n"
            "\tif(!BGI_IsCbg(src))\n"
            "\t\treturn 0x80000003u;\n"
            "\tif(h->version == 2)\n"
            "\t\treturn Cbg2_DecodeSizedParallel(src, srcSize, dst, parallelRun, poolUser, maxThreads);"
        )
        if old_entry not in cbgs:
            raise RuntimeError("BGI_CbgDecode not found in cbg.c")
        cbgs = cbgs.replace(old_entry, new_entry, 1)
        cbgs += (
            "\nuint32_t BGI_CbgDecode(const void* src, void* dst)\n"
            "{\n"
            "\treturn BGI_CbgDecodeSizedParallel(src, 0x7fffffffu, dst, NULL, NULL, 1);\n"
            "}\n"
        )
        cbg.write_text(cbgs, encoding="utf-8")

    # 6. src/base/cbg2.c: 9-bit LUT Huffman, static const chroma + clamp LUTs, direct 32-bit output & parallel bands
    cbg2 = root / "src/base/cbg2.c"
    cbg2s = cbg2.read_text(encoding="utf-8")
    if "/* V15 Parallel + LUT Cbg2 */" not in cbg2s:
        cb_b_vals = [int(_f32(_f32(1.772) * _f32(c - 128) + _f32(0.5)) + 256.0) - 256 for c in range(256)]
        cr_r_vals = [int(_f32(_f32(1.402) * _f32(c - 128) + _f32(0.5)) + 256.0) - 256 for c in range(256)]
        cb_g16_vals = [int(_f32(-0.34414) * (c - 128) * 65536.0) for c in range(256)]
        cr_g16_vals = [int((0.5 - _f32(0.71414) * (c - 128)) * 65536.0) for c in range(256)]
        clamp_vals = [0 if i < 256 else (255 if i > 511 else i - 256) for i in range(768)]

        def _fmt_arr(ctype: str, name: str, vals: list, per_line: int = 16) -> str:
            lines = [f"static const {ctype} {name}[{len(vals)}] = {{"]
            for idx in range(0, len(vals), per_line):
                chunk = ", ".join(str(v) for v in vals[idx : idx + per_line])
                lines.append("\t" + chunk + ("," if idx + per_line < len(vals) else ""))
            lines.append("};")
            return "\n".join(lines)

        luts_c = (
            "/* V15 Parallel + LUT Cbg2 */\n"
            + _fmt_arr("int16_t", "kCbg2CbToB", cb_b_vals) + "\n"
            + _fmt_arr("int16_t", "kCbg2CrToR", cr_r_vals) + "\n"
            + _fmt_arr("int32_t", "kCbg2CbToG16", cb_g16_vals, 8) + "\n"
            + _fmt_arr("int32_t", "kCbg2CrToG16", cr_g16_vals, 8) + "\n"
            + _fmt_arr("uint8_t", "kCbg2ClampTab", clamp_vals, 16) + "\n"
        )

        old_tobgr = (
            "// the original's tables: the chroma terms carry the + 0.5, the sum is truncated and clamped\n"
            "static uint8_t Clamp(float v)\n"
            "{\n"
            "\tint t = (int)(v + 256.0f) - 256;\n"
            "\treturn (uint8_t)(t < 0 ? 0 : t > 255 ? 255\n"
            "\t\t\t\t\t\t\t\t\t\t : t);\n"
            "}\n"
            "\n"
            "// one 8 x 8 block of Y, Cb, Cr samples to B G R (A untouched) at dst, rows `pitch` apart\n"
            "static void ToBgr(uint8_t* dst, int pitch, const uint8_t* y, const uint8_t* cb, const uint8_t* cr)\n"
            "{\n"
            "\tint r, c;\n"
            "\tfor(r = 0; r < 8; r++)\n"
            "\t{\n"
            "\t\tuint8_t* d = dst + r * pitch;\n"
            "\t\tfor(c = 0; c < 8; c++, d += 4)\n"
            "\t\t{\n"
            "\t\t\tfloat fy = (float)y[r * 8 + c];\n"
            "\t\t\tfloat fcb = (float)((int)cb[r * 8 + c] - 128), fcr = (float)((int)cr[r * 8 + c] - 128);\n"
            "\t\t\td[0] = Clamp(fy + (1.772f * fcb + 0.5f));\n"
            "\t\t\td[1] = Clamp(fy + (-0.34414f * fcb) + (0.5f - 0.71414f * fcr));\n"
            "\t\t\td[2] = Clamp(fy + (1.402f * fcr + 0.5f));\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_tobgr = (
            luts_c + "\n"
            "static void ToBgr(uint8_t* dst, int pitch, const uint8_t* y, const uint8_t* cb, const uint8_t* cr)\n"
            "{\n"
            "\tconst uint8_t* cl = kCbg2ClampTab + 256;\n"
            "\tint r, c;\n"
            "\tfor(r = 0; r < 8; r++)\n"
            "\t{\n"
            "\t\tuint8_t* d = dst + r * pitch;\n"
            "\t\tconst uint8_t* py = y + r * 8;\n"
            "\t\tconst uint8_t* pcb = cb + r * 8;\n"
            "\t\tconst uint8_t* pcr = cr + r * 8;\n"
            "\t\tfor(c = 0; c < 8; c++, d += 4)\n"
            "\t\t{\n"
            "\t\t\tint yv = py[c], cbv = pcb[c], crv = pcr[c];\n"
            "\t\t\td[0] = cl[yv + kCbg2CbToB[cbv]];\n"
            "\t\t\td[1] = cl[yv + ((kCbg2CbToG16[cbv] + kCbg2CrToG16[crv]) >> 16)];\n"
            "\t\t\td[2] = cl[yv + kCbg2CrToR[crv]];\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_tobgr not in cbg2s:
            raise RuntimeError("ToBgr not found in cbg2.c")
        cbg2s = cbg2s.replace(old_tobgr, new_tobgr, 1)

        fast_huff_c = (
            "typedef struct Cbg2Lut9\n"
            "{\n"
            "\tuint16_t val;\n"
            "\tuint8_t bits;\n"
            "\tuint8_t leaf;\n"
            "} Cbg2Lut9_t;\n"
            "\n"
            "static void BuildLut9(Cbg2Lut9_t lut[512], const CbgNode_t* nodes, int root, uint32_t leaves)\n"
            "{\n"
            "\tstruct { uint32_t node; uint32_t code; uint8_t depth; } stk[512];\n"
            "\tint sp = 0;\n"
            "\tif(root < 0)\n"
            "\t{\n"
            "\t\tmemset(lut, 0, sizeof(Cbg2Lut9_t) * 512);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tstk[sp].node = (uint32_t)root;\n"
            "\tstk[sp].code = 0;\n"
            "\tstk[sp].depth = 0;\n"
            "\tsp++;\n"
            "\twhile(sp > 0)\n"
            "\t{\n"
            "\t\tuint32_t nd, code;\n"
            "\t\tuint8_t depth;\n"
            "\t\tsp--;\n"
            "\t\tnd = stk[sp].node;\n"
            "\t\tcode = stk[sp].code;\n"
            "\t\tdepth = stk[sp].depth;\n"
            "\t\tif(nd < leaves || nd == 0xffffffffu)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sh = (uint32_t)(9 - depth), n = 1u << sh, base = code << sh, k;\n"
            "\t\t\tuint16_t sym = (uint16_t)(nd < leaves ? nd : 0);\n"
            "\t\t\tfor(k = 0; k < n; k++)\n"
            "\t\t\t{\n"
            "\t\t\t\tlut[base + k].val = sym;\n"
            "\t\t\t\tlut[base + k].bits = depth;\n"
            "\t\t\t\tlut[base + k].leaf = 1;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\telse if(depth == 9)\n"
            "\t\t{\n"
            "\t\t\tlut[code].val = (uint16_t)nd;\n"
            "\t\t\tlut[code].bits = 9;\n"
            "\t\t\tlut[code].leaf = 0;\n"
            "\t\t}\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\tstk[sp].node = nodes[nd].right;\n"
            "\t\t\tstk[sp].code = (code << 1) | 1u;\n"
            "\t\t\tstk[sp].depth = (uint8_t)(depth + 1);\n"
            "\t\t\tsp++;\n"
            "\t\t\tstk[sp].node = nodes[nd].left;\n"
            "\t\t\tstk[sp].code = code << 1;\n"
            "\t\t\tstk[sp].depth = (uint8_t)(depth + 1);\n"
            "\t\t\tsp++;\n"
            "\t\t}\n"
            "\t}\n"
            "}\n"
            "\n"
            "typedef struct FastBits2\n"
            "{\n"
            "\tconst uint8_t* p;\n"
            "\tuint32_t len;\n"
            "\tuint32_t fetchPos;\n"
            "\tuint64_t buf;\n"
            "\tuint32_t avail;\n"
            "\tuint64_t bitPos;\n"
            "} FastBits2_t;\n"
            "\n"
            "static inline void FastBits2_Init(FastBits2_t* fb, const uint8_t* p, uint32_t len)\n"
            "{\n"
            "\tfb->p = p;\n"
            "\tfb->len = len;\n"
            "\tfb->fetchPos = 0;\n"
            "\tfb->buf = 0;\n"
            "\tfb->avail = 0;\n"
            "\tfb->bitPos = 0;\n"
            "}\n"
            "\n"
            "static inline void FastBits2_Refill(FastBits2_t* fb)\n"
            "{\n"
            "\twhile(fb->avail <= 56)\n"
            "\t{\n"
            "\t\tuint64_t byte = fb->fetchPos < fb->len ? fb->p[fb->fetchPos] : 0;\n"
            "\t\tfb->fetchPos++;\n"
            "\t\tfb->buf |= byte << (56 - fb->avail);\n"
            "\t\tfb->avail += 8;\n"
            "\t}\n"
            "}\n"
            "\n"
            "static inline uint32_t FastBits2_Read(FastBits2_t* fb, uint32_t n)\n"
            "{\n"
            "\tuint32_t v;\n"
            "\tif(n == 0)\n"
            "\t\treturn 0;\n"
            "\tif(fb->avail < n)\n"
            "\t\tFastBits2_Refill(fb);\n"
            "\tv = (uint32_t)(fb->buf >> (64 - n));\n"
            "\tfb->buf <<= n;\n"
            "\tfb->avail -= n;\n"
            "\tfb->bitPos += n;\n"
            "\treturn v;\n"
            "}\n"
            "\n"
            "static inline uint32_t FastBits2_Symbol(FastBits2_t* fb, const Cbg2Lut9_t lut[512],\n"
            "\tconst CbgNode_t* nodes, uint32_t leaves)\n"
            "{\n"
            "\tCbg2Lut9_t e;\n"
            "\tuint32_t node;\n"
            "\tif(fb->avail < 9)\n"
            "\t\tFastBits2_Refill(fb);\n"
            "\te = lut[fb->buf >> 55];\n"
            "\tfb->buf <<= e.bits;\n"
            "\tfb->avail -= e.bits;\n"
            "\tfb->bitPos += e.bits;\n"
            "\tif(e.leaf)\n"
            "\t\treturn e.val;\n"
            "\tnode = e.val;\n"
            "\twhile(node >= leaves && node != 0xffffffffu)\n"
            "\t\tnode = FastBits2_Read(fb, 1) ? nodes[node].right : nodes[node].left;\n"
            "\treturn node < leaves ? node : 0;\n"
            "}\n"
            "\n"
            "static uint32_t DecodeDcFast(int16_t* coef, uint32_t count, const uint8_t* p, uint32_t len,\n"
            "\tconst Cbg2Lut9_t lut[512], const CbgNode_t* nodes)\n"
            "{\n"
            "\tFastBits2_t fb;\n"
            "\tint32_t pred = 0;\n"
            "\tuint32_t i;\n"
            "\tFastBits2_Init(&fb, p, len);\n"
            "\tfor(i = 0; i < count && (fb.bitPos >> 3) < len; i += 64)\n"
            "\t{\n"
            "\t\tuint32_t s = FastBits2_Symbol(&fb, lut, nodes, DC_SYMBOLS);\n"
            "\t\tuint32_t raw = FastBits2_Read(&fb, s);\n"
            "\t\tpred = (int16_t)(pred + SignExtend(raw, s));\n"
            "\t\tcoef[i] = (int16_t)pred;\n"
            "\t}\n"
            "\treturn (uint32_t)((fb.bitPos + 7) >> 3);\n"
            "}\n"
            "\n"
            "static void DecodeAcFast(int16_t* coef, uint32_t count, const uint8_t* p, uint32_t len,\n"
            "\tconst Cbg2Lut9_t lut[512], const CbgNode_t* nodes)\n"
            "{\n"
            "\tFastBits2_t fb;\n"
            "\tuint32_t i;\n"
            "\tFastBits2_Init(&fb, p, len);\n"
            "\tfor(i = 0; i < count && (fb.bitPos >> 3) < len; i += 64)\n"
            "\t{\n"
            "\t\tuint32_t k = 1;\n"
            "\t\twhile(k < 64)\n"
            "\t\t{\n"
            "\t\t\tuint32_t s = FastBits2_Symbol(&fb, lut, nodes, AC_SYMBOLS), size;\n"
            "\t\t\tif(s == 0)\n"
            "\t\t\t\tbreak;\n"
            "\t\t\tif(s == 0x0f)\n"
            "\t\t\t{\n"
            "\t\t\t\tk += 16;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tk += s & 15;\n"
            "\t\t\tsize = s >> 4;\n"
            "\t\t\tif(k < 64)\n"
            "\t\t\t\tcoef[i + gZigzag[k]] = (int16_t)SignExtend(FastBits2_Read(&fb, size), size);\n"
            "\t\t\telse\n"
            "\t\t\t\t(void)FastBits2_Read(&fb, size);\n"
            "\t\t\tk++;\n"
            "\t\t}\n"
            "\t}\n"
            "}\n"
        )

        old_decoder = cbg2s[cbg2s.index("// ---- the decoder ---"):]
        new_decoder = (
            "// ---- the decoder ------------------------------------------------------------------------------\n\n"
            + fast_huff_c + "\n"
            "typedef struct Cbg2BandJob\n"
            "{\n"
            "\tconst uint8_t* stream;\n"
            "\tconst uint8_t* end;\n"
            "\tconst uint8_t* offsets;\n"
            "\tuint32_t len;\n"
            "\tuint32_t cols;\n"
            "\tuint32_t rows;\n"
            "\tuint32_t padW;\n"
            "\tuint32_t bmBytes;\n"
            "\tuint32_t bandCoefs;\n"
            "\tconst CbgNode_t* dcNodes;\n"
            "\tconst CbgNode_t* acNodes;\n"
            "\tint dcRoot;\n"
            "\tint acRoot;\n"
            "\tCbg2Lut9_t dcLut[512];\n"
            "\tCbg2Lut9_t acLut[512];\n"
            "\tfloat q[2][64];\n"
            "\tuint8_t* buf;\n"
            "\tuint32_t nextRow;\n"
            "} Cbg2BandJob_t;\n"
            "\n"
            "static void Cbg2_DecodeOneBand(const Cbg2BandJob_t* j, uint32_t r, int16_t* coef)\n"
            "{\n"
            "\tuint32_t off = Le32(j->offsets + r * 4), next = Le32(j->offsets + (r + 1) * 4);\n"
            "\tuint32_t count, used, planeCoefs, k = 0, c;\n"
            "\tconst uint8_t* band = j->stream + off;\n"
            "\tconst uint8_t* bitmap = band;\n"
            "\tuint8_t plane[3][64];\n"
            "\tuint32_t remLen;\n"
            "\tif(off >= j->len || j->len - off <= j->bmBytes)\n"
            "\t\treturn;\n"
            "\tif(next < off || next > j->len)\n"
            "\t\tnext = j->len;\n"
            "\tcount = ReadVarint(band + j->bmBytes, j->end, &used);\n"
            "\tif(count > j->bandCoefs)\n"
            "\t\tcount = j->bandCoefs;\n"
            "\tplaneCoefs = count / 8 / 3 * 8;\n"
            "\tif(planeCoefs == 0)\n"
            "\t\treturn;\n"
            "\tmemset(coef, 0, (size_t)count * sizeof(int16_t));\n"
            "\tremLen = next > off + j->bmBytes + used ? next - off - j->bmBytes - used : 0;\n"
            "\tif(remLen < 0x40000000u)\n"
            "\t{\n"
            "\t\tconst uint8_t* bp = band + j->bmBytes + used;\n"
            "\t\tuint32_t dcBytes = 0;\n"
            "\t\tif(j->dcRoot >= 0)\n"
            "\t\t\tdcBytes = DecodeDcFast(coef, count, bp, remLen, j->dcLut, j->dcNodes);\n"
            "\t\tif(j->acRoot >= 0 && remLen > dcBytes)\n"
            "\t\t\tDecodeAcFast(coef, count, bp + dcBytes, remLen - dcBytes, j->acLut, j->acNodes);\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tBits_t b;\n"
            "\t\tb.p = band + j->bmBytes + used;\n"
            "\t\tb.len = remLen;\n"
            "\t\tb.pos = 0;\n"
            "\t\tb.bit = 0;\n"
            "\t\tif(j->dcRoot >= 0)\n"
            "\t\t\tDecodeDc(coef, count, &b, j->dcNodes, (uint32_t)j->dcRoot);\n"
            "\t\tif(j->acRoot >= 0)\n"
            "\t\t{\n"
            "\t\t\tb.p += b.pos;\n"
            "\t\t\tb.len = b.len > b.pos ? b.len - b.pos : 0;\n"
            "\t\t\tb.pos = 0;\n"
            "\t\t\tDecodeAc(coef, count, &b, j->acNodes, (uint32_t)j->acRoot);\n"
            "\t\t}\n"
            "\t}\n"
            "\tfor(c = 0; c < j->cols && (k + 1) * 64 <= planeCoefs; c++)\n"
            "\t{\n"
            "\t\tint p;\n"
            "\t\tif(!(bitmap[c >> 3] & (1u << (c & 7))))\n"
            "\t\t\tcontinue;\n"
            "\t\tfor(p = 0; p < 3; p++)\n"
            "\t\t\tIdct(plane[p], coef + (uint32_t)p * planeCoefs + k * 64, j->q[p ? 1 : 0]);\n"
            "\t\tToBgr(j->buf + ((size_t)r * 8 * j->padW + (size_t)c * 8) * 4, (int)j->padW * 4, plane[0], plane[1], plane[2]);\n"
            "\t\tk++;\n"
            "\t}\n"
            "}\n"
            "\n"
            "static void Cbg2_BandWorker(void* taskCtx)\n"
            "{\n"
            "#if defined(__GNUC__)\n"
            "\tCbg2BandJob_t* j = (Cbg2BandJob_t*)taskCtx;\n"
            "\tint16_t* coef = (int16_t*)BGI_Alloc(j->bandCoefs * sizeof(int16_t));\n"
            "\tif(!coef)\n"
            "\t\treturn;\n"
            "\tfor(;;)\n"
            "\t{\n"
            "\t\tuint32_t r = __atomic_fetch_add(&j->nextRow, 1u, __ATOMIC_RELAXED);\n"
            "\t\tif(r >= j->rows)\n"
            "\t\t\tbreak;\n"
            "\t\tCbg2_DecodeOneBand(j, r, coef);\n"
            "\t}\n"
            "\tBGI_Free(coef);\n"
            "#else\n"
            "\t(void)taskCtx;\n"
            "#endif\n"
            "}\n"
            "\n"
            "int Cbg2_FrameParallel(const uint8_t* stream, uint32_t len, const uint8_t* quant, uint32_t w, uint32_t hgt,\n"
            "\tint alpha, uint8_t* buf, BgiCodecParallelRun_t parallelRun, void* poolUser, int maxThreads)\n"
            "{\n"
            "\tconst uint8_t* end = stream + len;\n"
            "\tuint32_t weights[AC_SYMBOLS], n, i, r;\n"
            "\tuint32_t padW = (w + 7) & ~7u, padH = (hgt + 7) & ~7u, cols = padW / 8, rows = padH / 8;\n"
            "\tuint32_t bmBytes = (cols + 7) / 8, bandCoefs = cols * 3 * 64, bufLen = padW * padH * 4;\n"
            "\tCbgNode_t *dcNodes, *acNodes;\n"
            "\tCbg2BandJob_t* job;\n"
            "\tint ok = 1;\n"
            "\n"
            "\tjob = (Cbg2BandJob_t*)BGI_Alloc(sizeof *job);\n"
            "\tfor(i = 0; i < 64; i++)\n"
            "\t{\n"
            "\t\tdouble aan = gAan[i / 8] * gAan[i % 8];\n"
            "\t\tjob->q[0][i] = (float)(quant[i] * aan);\n"
            "\t\tjob->q[1][i] = (float)(quant[64 + i] * aan);\n"
            "\t}\n"
            "\tn = 0;\n"
            "\tfor(i = 0; i < DC_SYMBOLS; i++)\n"
            "\t{\n"
            "\t\tuint32_t used;\n"
            "\t\tweights[i] = ReadVarint(stream + n, end, &used);\n"
            "\t\tn += used;\n"
            "\t}\n"
            "\tdcNodes = (CbgNode_t*)BGI_Alloc(sizeof(CbgNode_t) * (2 * DC_SYMBOLS - 1));\n"
            "\tjob->dcRoot = BuildTree(dcNodes, weights, DC_SYMBOLS);\n"
            "\tfor(i = 0; i < AC_SYMBOLS; i++)\n"
            "\t{\n"
            "\t\tuint32_t used;\n"
            "\t\tweights[i] = ReadVarint(stream + n, end, &used);\n"
            "\t\tn += used;\n"
            "\t}\n"
            "\tacNodes = (CbgNode_t*)BGI_Alloc(sizeof(CbgNode_t) * (2 * AC_SYMBOLS - 1));\n"
            "\tjob->acRoot = BuildTree(acNodes, weights, AC_SYMBOLS);\n"
            "\tif(n > len || (len - n) / 4 < rows + 1)\n"
            "\t{\n"
            "\t\tBGI_Free(acNodes);\n"
            "\t\tBGI_Free(dcNodes);\n"
            "\t\tBGI_Free(job);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tBuildLut9(job->dcLut, dcNodes, job->dcRoot, DC_SYMBOLS);\n"
            "\tBuildLut9(job->acLut, acNodes, job->acRoot, AC_SYMBOLS);\n"
            "\tjob->stream = stream;\n"
            "\tjob->end = end;\n"
            "\tjob->offsets = stream + n;\n"
            "\tjob->len = len;\n"
            "\tjob->cols = cols;\n"
            "\tjob->rows = rows;\n"
            "\tjob->padW = padW;\n"
            "\tjob->bmBytes = bmBytes;\n"
            "\tjob->bandCoefs = bandCoefs;\n"
            "\tjob->dcNodes = dcNodes;\n"
            "\tjob->acNodes = acNodes;\n"
            "\tjob->buf = buf;\n"
            "\tjob->nextRow = 0;\n"
            "\n"
            "#if defined(__GNUC__)\n"
            "\tif(parallelRun && maxThreads > 1 && rows >= 4)\n"
            "\t{\n"
            "\t\tparallelRun(poolUser, Cbg2_BandWorker, job, maxThreads);\n"
            "\t}\n"
            "\telse\n"
            "#endif\n"
            "\t{\n"
            "\t\tint16_t* coef = (int16_t*)BGI_Alloc(bandCoefs * sizeof(int16_t));\n"
            "\t\t(void)parallelRun;\n"
            "\t\t(void)poolUser;\n"
            "\t\t(void)maxThreads;\n"
            "\t\tfor(r = 0; r < rows; r++)\n"
            "\t\t\tCbg2_DecodeOneBand(job, r, coef);\n"
            "\t\tBGI_Free(coef);\n"
            "\t}\n"
            "\n"
            "\tif(alpha == CBG2_ALPHA_NONE)\n"
            "\t{\n"
            "\t\tfor(i = 3; i < bufLen; i += 4)\n"
            "\t\t\tbuf[i] = 0;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tuint32_t off = Le32(job->offsets + rows * 4), mode = 1;\n"
            "\t\tif(alpha == CBG2_ALPHA_MODE)\n"
            "\t\t{\n"
            "\t\t\tmode = off < len && len - off >= 4 ? Le32(stream + off) : 0;\n"
            "\t\t\toff += 4;\n"
            "\t\t}\n"
            "\t\tif(off >= len)\n"
            "\t\t\tok = 0;\n"
            "\t\telse if(mode == 1)\n"
            "\t\t\tAlphaLz(buf, bufLen, (int)padW * 4, stream + off, len - off);\n"
            "\t\telse if(mode == 2)\n"
            "\t\t\tAlphaBlocks(buf, padW, cols, rows, stream + off, len - off);\n"
            "\t\telse\n"
            "\t\t\tok = 0;\n"
            "\t}\n"
            "\tBGI_Free(acNodes);\n"
            "\tBGI_Free(dcNodes);\n"
            "\tBGI_Free(job);\n"
            "\treturn ok;\n"
            "}\n"
            "\n"
            "int Cbg2_Frame(const uint8_t* stream, uint32_t len, const uint8_t* quant, uint32_t w, uint32_t hgt, int alpha, uint8_t* buf)\n"
            "{\n"
            "\treturn Cbg2_FrameParallel(stream, len, quant, w, hgt, alpha, buf, NULL, NULL, 1);\n"
            "}\n"
            "\n"
            "uint32_t Cbg2_DecodeSizedParallel(const void* src, uint32_t srcSize, void* dst,\n"
            "\tBgiCodecParallelRun_t parallelRun, void* poolUser, int maxThreads)\n"
            "{\n"
            "\tconst CbgHeader_t* h = (const CbgHeader_t*)src;\n"
            "\tconst uint8_t* s = (const uint8_t*)src;\n"
            "\tuint8_t* table;\n"
            "\tuint32_t i, streamLen;\n"
            "\tuint32_t w = h->width, hgt = h->height, bpp = h->bpp & 0xffffu;\n"
            "\tuint32_t padW = (w + 7) & ~7u, padH = (hgt + 7) & ~7u, bufLen = padW * padH * 4;\n"
            "\tuint8_t* buf;\n"
            "\n"
            "\tif(h->encLen < 128)\n"
            "\t\treturn 0x80000003u;\n"
            "\ttable = (uint8_t*)BGI_Alloc(h->encLen);\n"
            "\tmemcpy(table, s + 0x30, h->encLen);\n"
            "\tCbgDecrypt(table, h->encLen, h->key);\n"
            "\tif(!CbgCheck(table, h->encLen, h->sum, h->xor))\n"
            "\t{\n"
            "\t\tBGI_Free(table);\n"
            "\t\treturn 0x80000004u;\n"
            "\t}\n"
            "\tmemcpy(dst, s + 0x10, 0x10);\n"
            "\tstreamLen = (srcSize != 0x7fffffffu && srcSize > 0x30u + h->encLen)\n"
            "\t\t? (srcSize - 0x30u - h->encLen) : 0x7fffffffu;\n"
            "\n"
            "\t/* Direct zero-copy decode into dst+0x10 for 8-aligned 32-bit images (800x600, 1280x720, etc.) */\n"
            "\tif(bpp == 32 && padW == w && padH == hgt)\n"
            "\t{\n"
            "\t\tuint8_t* direct = (uint8_t*)dst + 0x10;\n"
            "\t\tmemset(direct, 0, bufLen);\n"
            "\t\tif(!Cbg2_FrameParallel(s + 0x30 + h->encLen, streamLen, table, w, hgt, CBG2_ALPHA_MODE, direct,\n"
            "\t\t\tparallelRun, poolUser, maxThreads))\n"
            "\t\t{\n"
            "\t\t\tfor(i = 3; i < bufLen; i += 4)\n"
            "\t\t\t\tdirect[i] = 0xff;\n"
            "\t\t}\n"
            "\t\tBGI_Free(table);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\n"
            "\tbuf = (uint8_t*)BGI_Alloc(bufLen);\n"
            "\tmemset(buf, 0, bufLen);\n"
            "\tif(!Cbg2_FrameParallel(s + 0x30 + h->encLen, streamLen, table, w, hgt,\n"
            "\t\tbpp == 32 ? CBG2_ALPHA_MODE : CBG2_ALPHA_NONE, buf, parallelRun, poolUser, maxThreads))\n"
            "\t\tfor(i = 3; i < bufLen; i += 4)\n"
            "\t\t\tbuf[i] = 0xff;\n"
            "\tBGI_Free(table);\n"
            "\n"
            "\t{\n"
            "\t\tuint8_t* d = (uint8_t*)dst + 0x10;\n"
            "\t\tuint32_t y, x, bytes = bpp / 8;\n"
            "\t\tif(bytes == 4)\n"
            "\t\t{\n"
            "\t\t\tfor(y = 0; y < hgt; y++, d += (size_t)w * 4)\n"
            "\t\t\t\tmemcpy(d, buf + (size_t)y * padW * 4, (size_t)w * 4);\n"
            "\t\t}\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\tfor(y = 0; y < hgt; y++)\n"
            "\t\t\t{\n"
            "\t\t\t\tconst uint8_t* row = buf + (size_t)y * padW * 4;\n"
            "\t\t\t\tfor(x = 0; x < w; x++, row += 4, d += bytes)\n"
            "\t\t\t\t\tmemcpy(d, row, bytes);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "\tBGI_Free(buf);\n"
            "\treturn 0;\n"
            "}\n"
            "\n"
            "uint32_t Cbg2_Decode(const void* src, void* dst)\n"
            "{\n"
            "\treturn Cbg2_DecodeSizedParallel(src, 0x7fffffffu, dst, NULL, NULL, 1);\n"
            "}\n"
        )
        cbg2s = cbg2s.replace(old_decoder, new_decoder, 1)
        cbg2.write_text(cbg2s, encoding="utf-8")

    # 7. src/fs/loadfile.c: pool RawAlloc buffers & dispatch parallel CBG decoding
    lf = root / "src/fs/loadfile.c"
    lfs = lf.read_text(encoding="utf-8")
    if "RawAcquire(o," not in lfs:
        old_lfcbg = "\t\tif(BGI_CbgDecode(buf, out) == 0)"
        new_lfcbg = (
            "\t\tif(BGI_CbgDecodeSizedParallel(buf, n, out,\n"
            "\t\t\to->threadPool.run, o->threadPool.user,\n"
            "\t\t\to->gfx.workerPool ? o->gfx.workerPool->threads : 1) == 0)"
        )
        if old_lfcbg not in lfs:
            raise RuntimeError("LoadFile BGI_CbgDecode call not found in loadfile.c")
        lfs = lfs.replace(old_lfcbg, new_lfcbg, 1)

        old_rawalloc = (
            "// n bytes for a file as stored, with a zeroed tail so that the header tests never read past the data\n"
            "static uint8_t* RawAlloc(uint32_t n)\n"
            "{\n"
            "\tuint8_t* raw = (uint8_t*)BGI_Alloc((size_t)n + 0x30);\n"
            "\tmemset(raw + n, 0, 0x30);\n"
            "\treturn raw;\n"
            "}"
        )
        new_rawalloc = (
            "static uint8_t* RawAcquire(OpenBGI_t* o, uint32_t n, int* pooled)\n"
            "{\n"
            "\tsize_t need = (size_t)n + 0x30u;\n"
            "\tuint8_t* raw;\n"
            "#if defined(__GNUC__)\n"
            "\tif(__atomic_exchange_n(&o->perf.rawLoadInUse, 1, __ATOMIC_ACQUIRE) == 0)\n"
            "#else\n"
            "\tif(!o->perf.rawLoadInUse && (o->perf.rawLoadInUse = 1))\n"
            "#endif\n"
            "\t{\n"
            "\t\tif(o->perf.rawLoadCap < need)\n"
            "\t\t{\n"
            "\t\t\tsize_t cap = (need + 0xffffu) & ~(size_t)0xffffu;\n"
            "\t\t\tBGI_Free(o->perf.rawLoadBuf);\n"
            "\t\t\to->perf.rawLoadBuf = (uint8_t*)BGI_Alloc(cap);\n"
            "\t\t\to->perf.rawLoadCap = o->perf.rawLoadBuf ? cap : 0;\n"
            "\t\t}\n"
            "\t\tif(o->perf.rawLoadBuf)\n"
            "\t\t{\n"
            "\t\t\t*pooled = 1;\n"
            "\t\t\tmemset(o->perf.rawLoadBuf + n, 0, 0x30);\n"
            "\t\t\treturn o->perf.rawLoadBuf;\n"
            "\t\t}\n"
            "#if defined(__GNUC__)\n"
            "\t\t__atomic_store_n(&o->perf.rawLoadInUse, 0, __ATOMIC_RELEASE);\n"
            "#else\n"
            "\t\to->perf.rawLoadInUse = 0;\n"
            "#endif\n"
            "\t}\n"
            "\t*pooled = 0;\n"
            "\traw = (uint8_t*)BGI_Alloc(need);\n"
            "\tmemset(raw + n, 0, 0x30);\n"
            "\treturn raw;\n"
            "}\n"
            "\n"
            "static void RawRelease(OpenBGI_t* o, uint8_t* raw, int pooled)\n"
            "{\n"
            "\tif(pooled)\n"
            "#if defined(__GNUC__)\n"
            "\t\t__atomic_store_n(&o->perf.rawLoadInUse, 0, __ATOMIC_RELEASE);\n"
            "#else\n"
            "\t\to->perf.rawLoadInUse = 0;\n"
            "#endif\n"
            "\telse\n"
            "\t\tBGI_Free(raw);\n"
            "}"
        )
        if old_rawalloc not in lfs:
            raise RuntimeError("RawAlloc not found in loadfile.c")
        lfs = lfs.replace(old_rawalloc, new_rawalloc, 1)

        old_drcbg = "\t\tif(BGI_CbgDecode(src, to) != 0)"
        new_drcbg = (
            "\t\tif(BGI_CbgDecodeSizedParallel(src, srcSize, to,\n"
            "\t\t\to->threadPool.run, o->threadPool.user,\n"
            "\t\t\to->gfx.workerPool ? o->gfx.workerPool->threads : 1) != 0)"
        )
        if old_drcbg not in lfs:
            raise RuntimeError("DecodeRange BGI_CbgDecode call not found in loadfile.c")
        lfs = lfs.replace(old_drcbg, new_drcbg, 1)

        old_loose = (
            "\t{\n"
            "\t\traw = RawAlloc(total);\n"
            "\t\tif(File_Read(&f, raw, total) != total)\n"
            "\t\t\tr = 5;\n"
            "\t\telse\n"
            "\t\t\tr = DecodeRange(o, buf, raw, total, off, size, out);\n"
            "\t\tBGI_Free(raw);\n"
            "\t}"
        )
        new_loose = (
            "\t{\n"
            "\t\tint pooled = 0;\n"
            "\t\traw = RawAcquire(o, total, &pooled);\n"
            "\t\tif(File_Read(&f, raw, total) != total)\n"
            "\t\t\tr = 5;\n"
            "\t\telse\n"
            "\t\t\tr = DecodeRange(o, buf, raw, total, off, size, out);\n"
            "\t\tRawRelease(o, raw, pooled);\n"
            "\t}"
        )
        if old_loose not in lfs:
            raise RuntimeError("LoadLooseDecoded RawAlloc block not found in loadfile.c")
        lfs = lfs.replace(old_loose, new_loose, 1)

        old_arcdec = (
            "\traw = RawAlloc(n);\n"
            "\tr = ArcMgr_Read(o, o->files.arcMgr, raw, path, name) == n ? DecodeRange(o, dst, raw, n, off, size, &out) : 5;\n"
            "\tBGI_Free(raw);"
        )
        new_arcdec = (
            "\t{\n"
            "\t\tint pooled = 0;\n"
            "\t\tuint32_t arcGot;\n"
            "\t\traw = RawAcquire(o, n, &pooled);\n"
            "\t\tarcGot = ArcMgr_Read(o, o->files.arcMgr, raw, path, name);\n"
            "\t\tif(arcGot != n)\n"
            "\t\t{\n"
            "\t\t\tfprintf(stderr, \"openbgi-load: ArcMgr_Read short read (got=%u, expected=%u) for '%s' in '%s'\\n\", (unsigned)arcGot, (unsigned)n, name ? name : \"?\", path ? path : \"?\");\n"
            "\t\t\tfflush(stderr);\n"
            "\t\t\tr = 5;\n"
            "\t\t}\n"
            "\t\telse\n"
            "\t\t{\n"
            "\t\t\tr = DecodeRange(o, dst, raw, n, off, size, &out);\n"
            "\t\t\tif(r == 5 || r == 6)\n"
            "\t\t\t{\n"
            "\t\t\t\tchar mstr[9];\n"
            "\t\t\t\tint mi;\n"
            "\t\t\t\tfor(mi = 0; mi < 8; mi++) { uint8_t mc = (uint32_t)mi < n ? raw[mi] : 0; mstr[mi] = (mc >= 0x20 && mc < 0x7f) ? (char)mc : '.'; }\n"
            "\t\t\t\tmstr[8] = 0;\n"
            "\t\t\t\tfprintf(stderr, \"openbgi-load: DecodeRange failed (r=%d, n=%u, off=%u, req=%u, magic=%02X%02X%02X%02X%02X%02X%02X%02X '%s') for '%s' in '%s'\\n\", r, (unsigned)n, (unsigned)off, (unsigned)size, n>0?raw[0]:0, n>1?raw[1]:0, n>2?raw[2]:0, n>3?raw[3]:0, n>4?raw[4]:0, n>5?raw[5]:0, n>6?raw[6]:0, n>7?raw[7]:0, mstr, name ? name : \"?\", path ? path : \"?\");\n"
            "\t\t\t\tfflush(stderr);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tRawRelease(o, raw, pooled);\n"
            "\t}"
        )
        if old_arcdec not in lfs:
            raise RuntimeError("ArcReadDecoded RawAlloc block not found in loadfile.c")
        lfs = lfs.replace(old_arcdec, new_arcdec, 1)
        if "#include <stdio.h>" not in lfs:
            lfs = "#include <stdio.h>\n" + lfs
        lf.write_text(lfs, encoding="utf-8")


def patch_v15_fast_blitters_and_glyphs(root: Path) -> None:
    """V15: 64-bit 2-pixel SWAR full-screen fade/crossfade blitters, 4-to-8 pixel
    transparent/opaque span fast-skips across blit.c / blit_modes.c / blit_filter.c,
    Lerp7/Lerp8 rule-wipe transitions, and 64-bit SWAR 8x8 cold glyph downsampling
    with fused row-major ink-extent tracking in font.c."""

    # 1. src/gfx/blit.c
    bp = root / "src/gfx/blit.c"
    bs = bp.read_text(encoding="utf-8")
    if "/* V15 4-px span AlphaCopy32_To1 */" not in bs:
        old_ac1 = (
            "static void AlphaCopy32_To1(Bmp_t* dst, const Bmp_t* src)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x], dv = d[x];\n"
            "\t\t\tif(!(sv & 0xfe000000u))\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, sv, sv >> 25);\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_ac1 = (
            "/* V15 4-px span AlphaCopy32_To1 */\n"
            "static void AlphaCopy32_To1(Bmp_t* dst, const Bmp_t* src)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x + 4 <= src->w; )\n"
            "\t\t{\n"
            "\t\t\tif(((s[x] | s[x + 1] | s[x + 2] | s[x + 3]) & 0xfe000000u) == 0)\n"
            "\t\t\t{\n"
            "\t\t\t\tx += 4;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\t{\n"
            "\t\t\t\tint end = x + 4;\n"
            "\t\t\t\tfor(; x < end; x++)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tuint32_t sv = s[x];\n"
            "\t\t\t\t\tif(sv & 0xfe000000u)\n"
            "\t\t\t\t\t{\n"
            "\t\t\t\t\t\tuint32_t dv = d[x];\n"
            "\t\t\t\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, sv, sv >> 25);\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tfor(; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x];\n"
            "\t\t\tif(sv & 0xfe000000u)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t dv = d[x];\n"
            "\t\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, sv, sv >> 25);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_ac1 not in bs:
            raise RuntimeError("AlphaCopy32_To1 not found in blit.c")
        bs = bs.replace(old_ac1, new_ac1, 1)

        old_ac2_head = (
            "static void AlphaCopy32_To2(Bmp_t* dst, const Bmp_t* src)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x], dv, sa = sv >> 24, da, t, ra, fs, fd, rb, g;\n"
            "\t\t\tuint64_t rcp;\n"
            "\t\t\tif(!sa)\n"
            "\t\t\t\tcontinue;"
        )
        new_ac2_head = (
            "static void AlphaCopy32_To2(Bmp_t* dst, const Bmp_t* src)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv, dv, sa, da, t, ra, fs, fd, rb, g;\n"
            "\t\t\tuint64_t rcp;\n"
            "\t\t\tif(x + 4 <= src->w)\n"
            "\t\t\t{\n"
            "\t\t\t\tif(((s[x] | s[x + 1] | s[x + 2] | s[x + 3]) & 0xff000000u) == 0)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tx += 3;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif(((s[x] & s[x + 1] & s[x + 2] & s[x + 3]) & 0xff000000u) == 0xff000000u)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tmemcpy(d + x, s + x, 16);\n"
            "\t\t\t\t\tx += 3;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tsv = s[x];\n"
            "\t\t\tsa = sv >> 24;\n"
            "\t\t\tif(!sa)\n"
            "\t\t\t\tcontinue;"
        )
        if old_ac2_head not in bs:
            raise RuntimeError("AlphaCopy32_To2 head not found in blit.c")
        bs = bs.replace(old_ac2_head, new_ac2_head, 1)

        old_bp = (
            "static void Blend32_Plain(Bmp_t* dst, const Bmp_t* src, int level)\n"
            "{\n"
            "\tint l2 = level >> 1, y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x];\n"
            "\t\t\td[x] = (sv & 0xff000000u) | Lerp7(sv, d[x], (uint32_t)l2);\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_bp = (
            "static void Blend32_Plain(Bmp_t* dst, const Bmp_t* src, int level)\n"
            "{\n"
            "\tint l2 = level >> 1, y, x;\n"
            "\tuint64_t w64 = (uint64_t)(uint32_t)l2, inv64 = (uint64_t)(uint32_t)(128 - l2);\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x + 2 <= src->w; x += 2)\n"
            "\t\t{\n"
            "\t\t\tuint64_t s64, d64, rb, g, out64;\n"
            "\t\t\tmemcpy(&s64, s + x, 8);\n"
            "\t\t\tmemcpy(&d64, d + x, 8);\n"
            "\t\t\trb = (((s64 & 0x00ff00ff00ff00ffull) * inv64 + (d64 & 0x00ff00ff00ff00ffull) * w64) >> 7) & 0x00ff00ff00ff00ffull;\n"
            "\t\t\tg = (((((s64 >> 8) & 0x000000ff000000ffull) * inv64 + ((d64 >> 8) & 0x000000ff000000ffull) * w64) >> 7) << 8) & 0x0000ff000000ff00ull;\n"
            "\t\t\tout64 = (s64 & 0xff000000ff000000ull) | rb | g;\n"
            "\t\t\tmemcpy(d + x, &out64, 8);\n"
            "\t\t}\n"
            "\t\tfor(; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x];\n"
            "\t\t\td[x] = (sv & 0xff000000u) | Lerp7(sv, d[x], (uint32_t)l2);\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_bp not in bs:
            raise RuntimeError("Blend32_Plain not found in blit.c")
        bs = bs.replace(old_bp, new_bp, 1)

        old_b21 = (
            "static void Blend32_2to1(Bmp_t* dst, const Bmp_t* src, int level)\n"
            "{\n"
            "\tint inv = 0x100 - level, y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x], dv = d[x];\n"
            "\t\t\tif(!(sv & 0xfe000000u))\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, sv, ((sv >> 25) * (uint32_t)inv) >> 8);\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_b21 = (
            "static void Blend32_2to1(Bmp_t* dst, const Bmp_t* src, int level)\n"
            "{\n"
            "\tint inv = 0x100 - level, y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x + 4 <= src->w; )\n"
            "\t\t{\n"
            "\t\t\tif(((s[x] | s[x + 1] | s[x + 2] | s[x + 3]) & 0xfe000000u) == 0)\n"
            "\t\t\t{\n"
            "\t\t\t\tx += 4;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\t{\n"
            "\t\t\t\tint end = x + 4;\n"
            "\t\t\t\tfor(; x < end; x++)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tuint32_t sv = s[x];\n"
            "\t\t\t\t\tif(sv & 0xfe000000u)\n"
            "\t\t\t\t\t{\n"
            "\t\t\t\t\t\tuint32_t dv = d[x];\n"
            "\t\t\t\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, sv, ((sv >> 25) * (uint32_t)inv) >> 8);\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tfor(; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x];\n"
            "\t\t\tif(sv & 0xfe000000u)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t dv = d[x];\n"
            "\t\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, sv, ((sv >> 25) * (uint32_t)inv) >> 8);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_b21 not in bs:
            raise RuntimeError("Blend32_2to1 not found in blit.c")
        bs = bs.replace(old_b21, new_b21, 1)

        old_cf32 = (
            "static void CrossfadeTo32(Bmp_t* tmp, const Bmp_t* a, const Bmp_t* b, int ratio)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < a->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* pa = (const uint32_t*)ROW(a, y);\n"
            "\t\tconst uint32_t* pb = (const uint32_t*)ROW(b, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(tmp, y);\n"
            "\t\tfor(x = 0; x < a->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t av = pa[x], bv = pb[x];\n"
            "\t\t\tint i, out = 0;\n"
            "\t\t\tfor(i = 0; i < 32; i += 8)\n"
            "\t\t\t{\n"
            "\t\t\t\tint ac = (int)((av >> i) & 0xff), bc = (int)((bv >> i) & 0xff);\n"
            "\t\t\t\tout |= Sat8(ac + (((bc - ac) * ratio) >> 8)) << i;\n"
            "\t\t\t}\n"
            "\t\t\td[x] = (uint32_t)out;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_cf32 = (
            "static void CrossfadeTo32(Bmp_t* tmp, const Bmp_t* a, const Bmp_t* b, int ratio)\n"
            "{\n"
            "\tint y, x;\n"
            "\tif((unsigned)ratio <= 0x100u)\n"
            "\t{\n"
            "\t\tuint64_t r64 = (uint64_t)(uint32_t)ratio, inv64 = (uint64_t)(uint32_t)(0x100 - ratio);\n"
            "\t\tfor(y = 0; y < a->h; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint32_t* pa = (const uint32_t*)ROW(a, y);\n"
            "\t\t\tconst uint32_t* pb = (const uint32_t*)ROW(b, y);\n"
            "\t\t\tuint32_t* d = (uint32_t*)ROW(tmp, y);\n"
            "\t\t\tfor(x = 0; x + 2 <= a->w; x += 2)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint64_t a64, b64, lo, hi, out64;\n"
            "\t\t\t\tmemcpy(&a64, pa + x, 8);\n"
            "\t\t\t\tmemcpy(&b64, pb + x, 8);\n"
            "\t\t\t\tlo = (((a64 & 0x00ff00ff00ff00ffull) * inv64 + (b64 & 0x00ff00ff00ff00ffull) * r64) >> 8) & 0x00ff00ff00ff00ffull;\n"
            "\t\t\t\thi = ((((a64 >> 8) & 0x00ff00ff00ff00ffull) * inv64 + ((b64 >> 8) & 0x00ff00ff00ff00ffull) * r64)) & 0xff00ff00ff00ff00ull;\n"
            "\t\t\t\tout64 = lo | hi;\n"
            "\t\t\t\tmemcpy(d + x, &out64, 8);\n"
            "\t\t\t}\n"
            "\t\t\tfor(; x < a->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t av = pa[x], bv = pb[x];\n"
            "\t\t\t\tuint32_t lo = (((av & 0x00ff00ffu) * (uint32_t)inv64 + (bv & 0x00ff00ffu) * (uint32_t)r64) >> 8) & 0x00ff00ffu;\n"
            "\t\t\t\tuint32_t hi = ((((av >> 8) & 0x00ff00ffu) * (uint32_t)inv64 + ((bv >> 8) & 0x00ff00ffu) * (uint32_t)r64)) & 0xff00ff00u;\n"
            "\t\t\t\td[x] = lo | hi;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tfor(y = 0; y < a->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* pa = (const uint32_t*)ROW(a, y);\n"
            "\t\tconst uint32_t* pb = (const uint32_t*)ROW(b, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(tmp, y);\n"
            "\t\tfor(x = 0; x < a->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t av = pa[x], bv = pb[x];\n"
            "\t\t\tint i, out = 0;\n"
            "\t\t\tfor(i = 0; i < 32; i += 8)\n"
            "\t\t\t{\n"
            "\t\t\t\tint ac = (int)((av >> i) & 0xff), bc = (int)((bv >> i) & 0xff);\n"
            "\t\t\t\tout |= Sat8(ac + (((bc - ac) * ratio) >> 8)) << i;\n"
            "\t\t\t}\n"
            "\t\t\td[x] = (uint32_t)out;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_cf32 not in bs:
            raise RuntimeError("CrossfadeTo32 not found in blit.c")
        bs = bs.replace(old_cf32, new_cf32, 1)

        old_cf_sp = (
            "static void Crossfade32(Bmp_t* dst, const Bmp_t* a, const Bmp_t* b, int ratio, int level)\n"
            "{\n"
            "\tint inv = 0x100 - level, y, x;\n"
            "\tfor(y = 0; y < a->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* pa = (const uint32_t*)ROW(a, y);\n"
            "\t\tconst uint32_t* pb = (const uint32_t*)ROW(b, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < a->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t av = pa[x], bv = pb[x], dv = d[x];\n"
            "\t\t\tint va = ((int)(av >> 24) * inv) >> 8; // table 1: (alpha * inv) >> 8\n"
            "\t\t\tint vb = ((int)(bv >> 24) * inv) >> 8;\n"
            "\t\t\tint ra = va + (((vb - va) * ratio) >> 8); // alpha lane of the lerp\n"
            "\t\t\tint i, out, wd;"
        )
        new_cf_sp = (
            "static void Crossfade32(Bmp_t* dst, const Bmp_t* a, const Bmp_t* b, int ratio, int level)\n"
            "{\n"
            "\tint inv = 0x100 - level, y, x;\n"
            "\tfor(y = 0; y < a->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* pa = (const uint32_t*)ROW(a, y);\n"
            "\t\tconst uint32_t* pb = (const uint32_t*)ROW(b, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < a->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t av, bv, dv;\n"
            "\t\t\tint va, vb, ra, i, out, wd;\n"
            "\t\t\tif(x + 4 <= a->w && (((pa[x] | pb[x] | pa[x + 1] | pb[x + 1] | pa[x + 2] | pb[x + 2] | pa[x + 3] | pb[x + 3]) & 0xff000000u) == 0))\n"
            "\t\t\t{\n"
            "\t\t\t\tx += 3;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tav = pa[x];\n"
            "\t\t\tbv = pb[x];\n"
            "\t\t\tif(!((av | bv) & 0xff000000u))\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\tdv = d[x];\n"
            "\t\t\tva = ((int)(av >> 24) * inv) >> 8;\n"
            "\t\t\tvb = ((int)(bv >> 24) * inv) >> 8;\n"
            "\t\t\tra = va + (((vb - va) * ratio) >> 8);"
        )
        if old_cf_sp not in bs:
            raise RuntimeError("Crossfade32 head not found in blit.c")
        bs = bs.replace(old_cf_sp, new_cf_sp, 1)
        bp.write_text(bs, encoding="utf-8")

    # 2. src/gfx/blit_filter.c: 8-pixel empty mask skips + Lerp7/Lerp8 in Blit_ColourThroughGray & ThroughGray_*
    bfp = root / "src/gfx/blit_filter.c"
    bfs = bfp.read_text(encoding="utf-8")
    if "/* V15 8-px span Blit_ColourThroughGray */" not in bfs:
        old_ctg_rgb = (
            "\tif(dst->mode == PM_RGB32)\n"
            "\t{\n"
            "\t\tfor(y = 0; y < dst->h; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* g = ROW(gray, y);\n"
            "\t\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\t\tfor(x = 0; x < dst->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tint w = g[x] >> 1, i, out;\n"
            "\t\t\t\tif(!w)\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\tout = (int)(d[x] & 0xff000000u);\n"
            "\t\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tint cc = (int)((colour >> i) & 0xff), dc = (int)((d[x] >> i) & 0xff);\n"
            "\t\t\t\t\tout |= Sat8((((cc - dc) * w) >> 7) + dc) << i;\n"
            "\t\t\t\t}\n"
            "\t\t\t\td[x] = (uint32_t)out;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}"
        )
        new_ctg_rgb = (
            "\t/* V15 8-px span Blit_ColourThroughGray */\n"
            "\tif(dst->mode == PM_RGB32)\n"
            "\t{\n"
            "\t\tuint32_t col24 = colour & 0x00ffffffu;\n"
            "\t\tfor(y = 0; y < dst->h; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* g = ROW(gray, y);\n"
            "\t\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\t\tfor(x = 0; x < dst->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tint w;\n"
            "\t\t\t\tuint32_t dv;\n"
            "\t\t\t\tif(x + 8 <= dst->w)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tuint64_t g64;\n"
            "\t\t\t\t\tmemcpy(&g64, g + x, 8);\n"
            "\t\t\t\t\tif((g64 & 0xfefefefefefefefeull) == 0)\n"
            "\t\t\t\t\t{\n"
            "\t\t\t\t\t\tx += 7;\n"
            "\t\t\t\t\t\tcontinue;\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t\tw = g[x] >> 1;\n"
            "\t\t\t\tif(!w)\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\tdv = d[x];\n"
            "\t\t\t\td[x] = (dv & 0xff000000u) | Lerp7(dv, col24, (uint32_t)w);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}"
        )
        if old_ctg_rgb not in bfs:
            raise RuntimeError("Blit_ColourThroughGray PM_RGB32 not found in blit_filter.c")
        bfs = bfs.replace(old_ctg_rgb, new_ctg_rgb, 1)

        old_ctg_argb = (
            "\t\t\tfor(x = 0; x < dst->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t sa = g[x], dv, da, t, ra, fs, fd, rb, gg;\n"
            "\t\t\t\tuint64_t rcp;\n"
            "\t\t\t\tif(!sa)\n"
            "\t\t\t\t\tcontinue;"
        )
        new_ctg_argb = (
            "\t\t\tfor(x = 0; x < dst->w; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t sa, dv, da, t, ra, fs, fd, rb, gg;\n"
            "\t\t\t\tuint64_t rcp;\n"
            "\t\t\t\tif(x + 8 <= dst->w)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tuint64_t g64;\n"
            "\t\t\t\t\tmemcpy(&g64, g + x, 8);\n"
            "\t\t\t\t\tif(g64 == 0)\n"
            "\t\t\t\t\t{\n"
            "\t\t\t\t\t\tx += 7;\n"
            "\t\t\t\t\t\tcontinue;\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t\tsa = g[x];\n"
            "\t\t\t\tif(!sa)\n"
            "\t\t\t\t\tcontinue;"
        )
        if old_ctg_argb not in bfs:
            raise RuntimeError("Blit_ColourThroughGray PM_ARGB32 loop not found in blit_filter.c")
        bfs = bfs.replace(old_ctg_argb, new_ctg_argb, 1)

        old_tgs = (
            "\t\t\tw = v >> 1;\n"
            "\t\t\tout = (int)(d[x] & 0xff000000u);\n"
            "\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t{\n"
            "\t\t\t\tint sc = (int)((s[x] >> i) & 0xff), dc = (int)((d[x] >> i) & 0xff);\n"
            "\t\t\t\tout |= Sat8((((sc - dc) * w) >> 7) + dc) << i;\n"
            "\t\t\t}\n"
            "\t\t\td[x] = (uint32_t)out;"
        )
        new_tgs = (
            "\t\t\tw = v >> 1;\n"
            "\t\t\t(void)i;\n"
            "\t\t\t(void)out;\n"
            "\t\t\td[x] = (d[x] & 0xff000000u) | Lerp7(d[x], s[x], (uint32_t)w);"
        )
        if old_tgs not in bfs:
            raise RuntimeError("ThroughGray_Small inner loop not found in blit_filter.c")
        bfs = bfs.replace(old_tgs, new_tgs, 1)

        old_tgw = (
            "\t\t\tw = table[idx];\n"
            "\t\t\tout = (int)(d[x] & 0xff000000u); // lane 3 multiplies by 0\n"
            "\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t{\n"
            "\t\t\t\tint sc = (int)((s[x] >> i) & 0xff), dc = (int)((d[x] >> i) & 0xff);\n"
            "\t\t\t\t// ((s - d) << 4) * (w << 4) >> 16 == ((s - d) * w) >> 8\n"
            "\t\t\t\tout |= Sat8((((sc - dc) * w) >> 8) + dc) << i;\n"
            "\t\t\t}\n"
            "\t\t\td[x] = (uint32_t)out;"
        )
        new_tgw = (
            "\t\t\tw = table[idx];\n"
            "\t\t\t(void)out;\n"
            "\t\t\td[x] = (d[x] & 0xff000000u) | Lerp8(d[x], s[x], (uint32_t)w);"
        )
        if old_tgw not in bfs:
            raise RuntimeError("ThroughGray_Wave inner loop not found in blit_filter.c")
        bfs = bfs.replace(old_tgw, new_tgw, 1)
        bfp.write_text(bfs, encoding="utf-8")

    # 3. src/gfx/font.c: early space shortcut + 64-bit SWAR 8x8 cold glyph box filter + fused ink-extent scan
    fp = root / "src/gfx/font.c"
    fs = fp.read_text(encoding="utf-8")
    if "/* V15 64-bit SWAR FontRaster_Render */" not in fs:
        old_fr = (
            "static void FontRaster_Render(OpenBGI_t* o, FontRaster_t* f, Glyph_t* g, uint8_t* cell, int code)\n"
            "{\n"
            "\tchar str[8];\n"
            "\tint len, x, y, size = f->size, cw = f->cellW, gw = f->renderW;\n"
            "\n"
            "\t// the character's bytes in the text encoding (Shift-JIS, or UTF-8 from \"81 00\")\n"
            "\tlen = TextPutChar(o, str, (uint32_t)code);\n"
            "\tstr[len] = 0;\n"
            "\tmemset(f->ss, 0, (size_t)f->ssBytes);\n"
            "\tTypeface_Render(f->os, str, len, f->ss, f->ssPitch, f->ssW, f->ssH);\n"
            "\n"
            "\tif(code == 0x20 || code == (o->enc.textUtf8 ? 0x3000 : 0x8140))\n"
            "\t{ // spaces: blank cell, half advance\n"
            "\t\tmemset(cell, 0, (size_t)f->cellBytes);\n"
            "\t\tg->left = 0;\n"
            "\t\tg->top = 0;\n"
            "\t\tg->right = size / 2 - 1;\n"
            "\t\tg->bottom = size - 1;\n"
            "\t\treturn;\n"
            "\t}\n"
            "\n"
            "\tif(o->font.aaScale > 1)\n"
            "\t{\n"
            "\t\tconst uint8_t* rowBase = f->ss;\n"
            "\t\tuint8_t* d = cell;\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* col = rowBase;\n"
            "\t\t\tfor(x = 0; x < gw; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tconst uint8_t* p = col;\n"
            "\t\t\t\tint sum = 0, i, j;\n"
            "\t\t\t\tfor(j = 0; j < o->font.aaScale; j++, p += f->ssPitch)\n"
            "\t\t\t\t\tfor(i = 0; i < o->font.aaScale; i++)\n"
            "\t\t\t\t\t\tsum += p[i];\n"
            "\t\t\t\t*d++ = (uint8_t)(sum >> o->font.aaShift);\n"
            "\t\t\t\tcol += o->font.aaScale;\n"
            "\t\t\t}\n"
            "\t\t\tfor(; x < cw; x++)\n"
            "\t\t\t\t*d++ = 0;\n"
            "\t\t\trowBase += f->ssPitch << o->font.aaRowShift;\n"
            "\t\t}\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tconst uint8_t* s = f->ss;\n"
            "\t\tuint8_t* d = cell;\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t{\n"
            "\t\t\tmemcpy(d, s, (size_t)gw);\n"
            "\t\t\tmemset(d + gw, 0, (size_t)(cw - gw));\n"
            "\t\t\td += cw;\n"
            "\t\t\ts += f->ssPitch;\n"
            "\t\t}\n"
            "\t}\n"
            "\n"
            "\t// ink extent: first and last column with a non-zero sample.  The\n"
            "\t// original leaves both uninitialised for a glyph without ink; a full\n"
            "\t// blank cell is used here.\n"
            "\tg->left = 0;\n"
            "\tg->right = f->glyphW - 1;\n"
            "\tg->top = 0;\n"
            "\tg->bottom = size - 1;\n"
            "\tfor(x = 0; x < gw; x++)\n"
            "\t{\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t\tif(cell[y * cw + x])\n"
            "\t\t\t\tbreak;\n"
            "\t\tif(y < size)\n"
            "\t\t{\n"
            "\t\t\tg->left = x;\n"
            "\t\t\tbreak;\n"
            "\t\t}\n"
            "\t}\n"
            "\tfor(x = gw - 1; x >= 0; x--)\n"
            "\t{\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t\tif(cell[y * cw + x])\n"
            "\t\t\t\tbreak;\n"
            "\t\tif(y < size)\n"
            "\t\t{\n"
            "\t\t\tg->right = x;\n"
            "\t\t\tbreak;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_fr = (
            "/* V15 64-bit SWAR FontRaster_Render */\n"
            "static void FontRaster_Render(OpenBGI_t* o, FontRaster_t* f, Glyph_t* g, uint8_t* cell, int code)\n"
            "{\n"
            "\tchar str[8];\n"
            "\tint len, x, y, size = f->size, cw = f->cellW, gw = f->renderW;\n"
            "\tint minX = gw, maxX = -1;\n"
            "\n"
            "\tif(code == 0x20 || code == (o->enc.textUtf8 ? 0x3000 : 0x8140))\n"
            "\t{ // spaces: blank cell, half advance (skip 100 KB memset & FreeType call)\n"
            "\t\tmemset(cell, 0, (size_t)f->cellBytes);\n"
            "\t\tg->left = 0;\n"
            "\t\tg->top = 0;\n"
            "\t\tg->right = size / 2 - 1;\n"
            "\t\tg->bottom = size - 1;\n"
            "\t\treturn;\n"
            "\t}\n"
            "\n"
            "\tlen = TextPutChar(o, str, (uint32_t)code);\n"
            "\tstr[len] = 0;\n"
            "\tmemset(f->ss, 0, (size_t)f->ssBytes);\n"
            "\tTypeface_Render(f->os, str, len, f->ss, f->ssPitch, f->ssW, f->ssH);\n"
            "\n"
            "\tif(o->font.aaScale == 8)\n"
            "\t{\n"
            "\t\tconst uint8_t* rowBase = f->ss;\n"
            "\t\tuint8_t* d = cell;\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* col = rowBase;\n"
            "\t\t\tfor(x = 0; x < gw; x++, col += 8)\n"
            "\t\t\t{\n"
            "\t\t\t\tconst uint8_t* p = col;\n"
            "\t\t\t\tuint64_t acc16 = 0;\n"
            "\t\t\t\tint j;\n"
            "\t\t\t\tuint8_t out;\n"
            "\t\t\t\tfor(j = 0; j < 8; j++, p += f->ssPitch)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tuint64_t v64;\n"
            "\t\t\t\t\tmemcpy(&v64, p, 8);\n"
            "\t\t\t\t\tif(v64)\n"
            "\t\t\t\t\t\tacc16 += (v64 & 0x00ff00ff00ff00ffull) + ((v64 >> 8) & 0x00ff00ff00ff00ffull);\n"
            "\t\t\t\t}\n"
            "\t\t\t\tout = (uint8_t)((((acc16 * 0x0001000100010001ull) >> 48) & 0xffffu) >> 6);\n"
            "\t\t\t\t*d++ = out;\n"
            "\t\t\t\tif(out)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tif(x < minX) minX = x;\n"
            "\t\t\t\t\tif(x > maxX) maxX = x;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tif(gw < cw)\n"
            "\t\t\t{\n"
            "\t\t\t\tmemset(d, 0, (size_t)(cw - gw));\n"
            "\t\t\t\td += cw - gw;\n"
            "\t\t\t}\n"
            "\t\t\trowBase += (size_t)f->ssPitch << 3;\n"
            "\t\t}\n"
            "\t}\n"
            "\telse if(o->font.aaScale > 1)\n"
            "\t{\n"
            "\t\tconst uint8_t* rowBase = f->ss;\n"
            "\t\tuint8_t* d = cell;\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t{\n"
            "\t\t\tconst uint8_t* col = rowBase;\n"
            "\t\t\tfor(x = 0; x < gw; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tconst uint8_t* p = col;\n"
            "\t\t\t\tint sum = 0, i, j;\n"
            "\t\t\t\tuint8_t out;\n"
            "\t\t\t\tfor(j = 0; j < o->font.aaScale; j++, p += f->ssPitch)\n"
            "\t\t\t\t\tfor(i = 0; i < o->font.aaScale; i++)\n"
            "\t\t\t\t\t\tsum += p[i];\n"
            "\t\t\t\tout = (uint8_t)(sum >> o->font.aaShift);\n"
            "\t\t\t\t*d++ = out;\n"
            "\t\t\t\tif(out)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tif(x < minX) minX = x;\n"
            "\t\t\t\t\tif(x > maxX) maxX = x;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tcol += o->font.aaScale;\n"
            "\t\t\t}\n"
            "\t\t\tfor(; x < cw; x++)\n"
            "\t\t\t\t*d++ = 0;\n"
            "\t\t\trowBase += f->ssPitch << o->font.aaRowShift;\n"
            "\t\t}\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tconst uint8_t* s = f->ss;\n"
            "\t\tuint8_t* d = cell;\n"
            "\t\tfor(y = 0; y < size; y++)\n"
            "\t\t{\n"
            "\t\t\tfor(x = 0; x < gw; x++)\n"
            "\t\t\t{\n"
            "\t\t\t\tuint8_t out = s[x];\n"
            "\t\t\t\td[x] = out;\n"
            "\t\t\t\tif(out)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tif(x < minX) minX = x;\n"
            "\t\t\t\t\tif(x > maxX) maxX = x;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tmemset(d + gw, 0, (size_t)(cw - gw));\n"
            "\t\t\td += cw;\n"
            "\t\t\ts += f->ssPitch;\n"
            "\t\t}\n"
            "\t}\n"
            "\n"
            "\tg->top = 0;\n"
            "\tg->bottom = size - 1;\n"
            "\tif(minX <= maxX)\n"
            "\t{\n"
            "\t\tg->left = minX;\n"
            "\t\tg->right = maxX;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tg->left = 0;\n"
            "\t\tg->right = f->glyphW - 1;\n"
            "\t}\n"
            "}"
        )
        if old_fr not in fs:
            raise RuntimeError("FontRaster_Render not found in font.c")
        fp.write_text(fs.replace(old_fr, new_fr, 1), encoding="utf-8")


def patch_v15_lockfree_and_modes(root: Path) -> None:
    """V15: Lock-free atomic job queues in Compositor_Worker and Gfx_CopyJob,
    single-job thread-wake guard in Gfx_UpdateScaled, and 4-pixel transparent-span
    fast skips + Scale3 in blit_modes.c."""

    # 1. src/gfx/compositor.c: lock-free atomic job pop in Compositor_Worker
    cpc = root / "src/gfx/compositor.c"
    cpcs = cpc.read_text(encoding="utf-8")
    if "__atomic_fetch_add(&c->nextJob" not in cpcs:
        old_cw = (
            "static int Compositor_Worker(OpenBGI_t* o, void* arg)\n"
            "{\n"
            "\tCompositor_t* c = (Compositor_t*)arg;\n"
            "\tBandJob_t job;\n"
            "\tObjNode_t* n;\n"
            "\tint got = 0, locked = WorkerPool_Lock(c->pool);\n"
            "\tif(c->nextJob < c->jobCount)\n"
            "\t{\n"
            "\t\tjob = c->jobs[c->nextJob++];\n"
            "\t\tgot = 1;\n"
            "\t}\n"
            "\tWorkerPool_Unlock(c->pool, locked);\n"
            "\tif(!got)\n"
            "\t\treturn 0;"
        )
        new_cw = (
            "static int Compositor_Worker(OpenBGI_t* o, void* arg)\n"
            "{\n"
            "\tCompositor_t* c = (Compositor_t*)arg;\n"
            "\tBandJob_t job;\n"
            "\tObjNode_t* n;\n"
            "#if defined(__GNUC__)\n"
            "\tint idx = __atomic_fetch_add(&c->nextJob, 1, __ATOMIC_RELAXED);\n"
            "\tif(idx >= c->jobCount)\n"
            "\t\treturn 0;\n"
            "\tjob = c->jobs[idx];\n"
            "#else\n"
            "\tint got = 0, locked = WorkerPool_Lock(c->pool);\n"
            "\tif(c->nextJob < c->jobCount)\n"
            "\t{\n"
            "\t\tjob = c->jobs[c->nextJob++];\n"
            "\t\tgot = 1;\n"
            "\t}\n"
            "\tWorkerPool_Unlock(c->pool, locked);\n"
            "\tif(!got)\n"
            "\t\treturn 0;\n"
            "#endif"
        )
        if old_cw not in cpcs:
            raise RuntimeError("Compositor_Worker lock block not found in compositor.c")
        cpc.write_text(cpcs.replace(old_cw, new_cw, 1), encoding="utf-8")

    # 2. src/gfx/mgr/frame.c: single-job guard in Gfx_UpdateScaled + lock-free atomic pop in Gfx_CopyJob
    frp = root / "src/gfx/mgr/frame.c"
    frs = frp.read_text(encoding="utf-8")
    if "__atomic_fetch_add(&g->copyJobNext" not in frs:
        old_us = (
            "\tWorkerPool_SetCallback(g->pool, CopyJobThunk, g);\n"
            "\tWorkerPool_Run(o, g->pool, 1);\n"
            "\tWorkerPool_SetCallback(g->pool, NULL, NULL);"
        )
        new_us = (
            "\tWorkerPool_SetCallback(g->pool, CopyJobThunk, g);\n"
            "\tWorkerPool_Run(o, g->pool, g->copyJobCount > 1);\n"
            "\tWorkerPool_SetCallback(g->pool, NULL, NULL);"
        )
        if old_us not in frs:
            raise RuntimeError("Gfx_UpdateScaled WorkerPool_Run not found in frame.c")
        frs = frs.replace(old_us, new_us, 1)

        old_cj = (
            "\tlocked = WorkerPool_Lock(g->pool);\n"
            "\tif((uint32_t)g->copyJobNext < (uint32_t)g->copyJobCount)\n"
            "\t{\n"
            "\t\tr = g->copyJobs[g->copyJobNext++];\n"
            "\t\tgot = 1;\n"
            "\t}\n"
            "\tWorkerPool_Unlock(g->pool, locked);\n"
            "\tif(!got)\n"
            "\t\treturn 0;"
        )
        new_cj = (
            "#if defined(__GNUC__)\n"
            "\t(void)locked;\n"
            "\t{\n"
            "\t\tint32_t idx = __atomic_fetch_add(&g->copyJobNext, 1, __ATOMIC_RELAXED);\n"
            "\t\tif((uint32_t)idx >= (uint32_t)g->copyJobCount)\n"
            "\t\t\treturn 0;\n"
            "\t\tr = g->copyJobs[idx];\n"
            "\t\tgot = 1;\n"
            "\t}\n"
            "#else\n"
            "\tlocked = WorkerPool_Lock(g->pool);\n"
            "\tif((uint32_t)g->copyJobNext < (uint32_t)g->copyJobCount)\n"
            "\t{\n"
            "\t\tr = g->copyJobs[g->copyJobNext++];\n"
            "\t\tgot = 1;\n"
            "\t}\n"
            "\tWorkerPool_Unlock(g->pool, locked);\n"
            "\tif(!got)\n"
            "\t\treturn 0;\n"
            "#endif"
        )
        if old_cj not in frs:
            raise RuntimeError("Gfx_CopyJob lock block not found in frame.c")
        frp.write_text(frs.replace(old_cj, new_cj, 1), encoding="utf-8")

    # 3. src/gfx/blit_modes.c: 4-pixel transparent-span skips + Scale3 in Erase32_To1
    bmp = root / "src/gfx/blit_modes.c"
    bms = bmp.read_text(encoding="utf-8")
    if "/* V15 4-px span blit_modes */" not in bms:
        for fn_head in ("static void Sub32(", "static void Mul32_Alpha(", "static void Screen32_Alpha("):
            idx = bms.find(fn_head)
            if idx < 0:
                raise RuntimeError(f"{fn_head} not found in blit_modes.c")
            old_inner = (
                "\t\tfor(x = 0; x < src->w; x++)\n"
                "\t\t{\n"
                "\t\t\tuint32_t sv = s[x], dv = d[x], out = dv & 0xff000000u;\n"
                "\t\t\tint w;\n"
                "\t\t\tif(!(sv & 0xfe000000u))\n"
                "\t\t\t\tcontinue;"
            )
            new_inner = (
                "\t\tfor(x = 0; x < src->w; x++)\n"
                "\t\t{\n"
                "\t\t\tuint32_t sv, dv, out;\n"
                "\t\t\tint w;\n"
                "\t\t\tif(x + 4 <= src->w && (((s[x] | s[x + 1] | s[x + 2] | s[x + 3]) & 0xfe000000u) == 0))\n"
                "\t\t\t{\n"
                "\t\t\t\tx += 3;\n"
                "\t\t\t\tcontinue;\n"
                "\t\t\t}\n"
                "\t\t\tsv = s[x];\n"
                "\t\t\tif(!(sv & 0xfe000000u))\n"
                "\t\t\t\tcontinue;\n"
                "\t\t\tdv = d[x];\n"
                "\t\t\tout = dv & 0xff000000u;"
            )
            sub = bms[idx:]
            if old_inner not in sub:
                raise RuntimeError(f"Inner loop of {fn_head} not found in blit_modes.c")
            bms = bms[:idx] + sub.replace(old_inner, new_inner, 1)

        old_er1 = (
            "static void Erase32_To1(Bmp_t* dst, const Bmp_t* src, int level)\n"
            "{\n"
            "\tint y, x, i;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv = s[x], dv = d[x], out = 0;\n"
            "\t\t\tint v;\n"
            "\t\t\tif(!(sv & 0xff000000u))\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\tv = 0x100 - (((int)(sv >> 24) * level) >> 8);\n"
            "\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t\tout |= (uint32_t)(((int)((dv >> i) & 0xff) * v) >> 8) << i;\n"
            "\t\t\td[x] = out;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_er1 = (
            "/* V15 4-px span blit_modes */\n"
            "static void Erase32_To1(Bmp_t* dst, const Bmp_t* src, int level)\n"
            "{\n"
            "\tint y, x;\n"
            "\tfor(y = 0; y < src->h; y++)\n"
            "\t{\n"
            "\t\tconst uint32_t* s = (const uint32_t*)ROW(src, y);\n"
            "\t\tuint32_t* d = (uint32_t*)ROW(dst, y);\n"
            "\t\tfor(x = 0; x < src->w; x++)\n"
            "\t\t{\n"
            "\t\t\tuint32_t sv;\n"
            "\t\t\tint v;\n"
            "\t\t\tif(x + 4 <= src->w && (((s[x] | s[x + 1] | s[x + 2] | s[x + 3]) & 0xff000000u) == 0))\n"
            "\t\t\t{\n"
            "\t\t\t\tx += 3;\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tsv = s[x];\n"
            "\t\t\tif(!(sv & 0xff000000u))\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\tv = 0x100 - (((int)(sv >> 24) * level) >> 8);\n"
            "\t\t\tif(v >= 0 && v <= 0x100)\n"
            "\t\t\t\td[x] = Scale3(d[x], (uint32_t)v, 8);\n"
            "\t\t\telse\n"
            "\t\t\t{\n"
            "\t\t\t\tuint32_t dv = d[x], out = 0;\n"
            "\t\t\t\tint i;\n"
            "\t\t\t\tfor(i = 0; i < 24; i += 8)\n"
            "\t\t\t\t\tout |= (uint32_t)(((int)((dv >> i) & 0xff) * v) >> 8) << i;\n"
            "\t\t\t\td[x] = out;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_er1 not in bms:
            raise RuntimeError("Erase32_To1 not found in blit_modes.c")
        bms = bms.replace(old_er1, new_er1, 1)
        bmp.write_text(bms, encoding="utf-8")



def patch_cursor_hide_preserve_pos(root: Path) -> None:
    """V28: Intercept OpenBGI_PointerPlace(-30001/-30002) to hide/show the cursor
    without moving its coordinates to (-100, -100) / top-left corner."""
    # 1. Locate OpenBGI_PointerPlace in src/
    pp_file = None
    for p in (root / "src").rglob("*.c"):
        txt = p.read_text(encoding="utf-8", errors="ignore")
        if "OpenBGI_PointerPlace(" in txt and "OpenBGI_PointerPlace(" in txt:
            if re.search(r"void\s+OpenBGI_PointerPlace\s*\(", txt):
                pp_file = p
                break
    if pp_file is None:
        print("patch_cursor_hide_preserve_pos: OpenBGI_PointerPlace not found, skipping")
        return

    s = pp_file.read_text(encoding="utf-8")
    if "g_bgi_cursor_force_hide" not in s:
        m = re.search(
            r"(void\s+OpenBGI_PointerPlace\s*\(\s*OpenBGI_t\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*int\s+([A-Za-z_][A-Za-z0-9_]*)\s*,\s*int\s+([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*\{)",
            s,
        )
        if m:
            o_var, x_var, y_var = m.group(2), m.group(3), m.group(4)
            inject = (
                "int g_bgi_cursor_force_hide = 0;\n\n"
                + m.group(1)
                + "\n"
                + f"\tif({x_var} == -30001 && {y_var} == -30001)\n"
                + "\t{\n"
                + "\t\tg_bgi_cursor_force_hide = 1;\n"
                + f"\t\tif({o_var})\n"
                + f"\t\t\t{o_var}->screen.dirtyAll = 1;\n"
                + "\t\treturn;\n"
                + "\t}\n"
                + f"\tif({x_var} == -30002 && {y_var} == -30002)\n"
                + "\t{\n"
                + "\t\tg_bgi_cursor_force_hide = 0;\n"
                + f"\t\tif({o_var})\n"
                + f"\t\t\t{o_var}->screen.dirtyAll = 1;\n"
                + "\t\treturn;\n"
                + "\t}\n"
                + "\tg_bgi_cursor_force_hide = 0;\n"
            )
            # Check if o->screen.dirtyAll exists in codebase; if not, omit that line safely
            has_dirty_all = any(
                "dirtyAll" in fp.read_text(encoding="utf-8", errors="ignore")
                for fp in (root / "src/include").rglob("*.h")
            )
            if not has_dirty_all:
                inject = inject.replace(f"\t\tif({o_var})\n\t\t\t{o_var}->screen.dirtyAll = 1;\n", "")
            s = s[:m.start()] + inject + s[m.end():]
            pp_file.write_text(s, encoding="utf-8")
            print(f"patch_cursor_hide_preserve_pos: patched OpenBGI_PointerPlace in {pp_file.relative_to(root)} (dirtyAll={has_dirty_all})")

    # 2. Suppress cursor drawing in src/sys/cursor.c when g_bgi_cursor_force_hide is set
    cur_p = root / "src/sys/cursor.c"
    if cur_p.exists():
        cs = cur_p.read_text(encoding="utf-8")
        if "g_bgi_cursor_force_hide" not in cs:
            decl = "extern int g_bgi_cursor_force_hide;\n"
            patched_any = False
            for fn_pat in [
                r"(void\s+Cursor_(?:Draw|Paint|Blit|Render|Composite|Overlay|Show)[A-Za-z0-9_]*\s*\([^)]*\)\s*\{)",
                r"(int\s+Cursor_(?:Draw|Paint|Blit|Render|Composite|Overlay|Visible|IsVisible)[A-Za-z0-9_]*\s*\([^)]*\)\s*\{)",
            ]:
                for mm in list(re.finditer(fn_pat, cs)):
                    sig = mm.group(1)
                    ret_stmt = "\treturn 0;\n" if sig.startswith("int") else "\treturn;\n"
                    cs = cs.replace(sig, sig + "\n\tif(g_bgi_cursor_force_hide)\n" + ret_stmt, 1)
                    patched_any = True
                    print(f"patch_cursor_hide_preserve_pos: hooked {sig.splitlines()[0]}")
            if patched_any:
                cs = decl + cs
                cur_p.write_text(cs, encoding="utf-8")
            else:
                print("patch_cursor_hide_preserve_pos: no Cursor_Draw/Visible function matched in cursor.c")


def generate_ffmovie_glue(root: Path) -> None:
    """V30: Inspect external/openbgi/include/openbgi_ffmovie.h and include/openbgi.h,
    parse OpenBGI_Host_t and OpenBGI_MovieDecoder_t, and emit source/host_ffmovie_glue.h
    wiring the 5 OpenBGI_FfMovie* callbacks cleanly into OpenBGI_Host_t."""
    ff_hdr = root / "include/openbgi_ffmovie.h"
    api_hdr = root / "include/openbgi.h"
    glue_out = root.parent.parent / "source/host_ffmovie_glue.h"
    if not ff_hdr.exists() or not api_hdr.exists():
        print("generate_ffmovie_glue: openbgi_ffmovie.h or openbgi.h not found")
        return

    api_txt = api_hdr.read_text(encoding="utf-8", errors="ignore")
    clean_api = re.sub(r"/\*.*?\*/", "", api_txt, flags=re.DOTALL)
    clean_api = re.sub(r"//[^\n]*", "", clean_api)

    # Extract OpenBGI_Host_t
    host_m = re.search(
        r"typedef\s+struct\s+[A-Za-z0-9_]*\s*\{([^}]*)\}\s*OpenBGI_Host_t\s*;",
        clean_api,
        flags=re.DOTALL,
    )
    host_body = host_m.group(1) if host_m else ""
    print("=== OpenBGI_Host_t ===")
    print(host_body.strip())
    print("=== end OpenBGI_Host_t ===")

    # Find the exact OpenBGI_MovieDecoder_t* field in OpenBGI_Host_t (NOT OpenBGI_MoviePlayer_t*)
    dec_field = None
    for fm in re.finditer(
        r"(?:const\s+)?OpenBGI_MovieDecoder_t\s*\*\s*([A-Za-z0-9_]+)\s*;",
        host_body,
    ):
        dec_field = fm.group(1)
        break

    # Extract OpenBGI_MovieDecoder_t struct definition
    dec_m = re.search(
        r"typedef\s+struct\s+[A-Za-z0-9_]*\s*\{([^}]*)\}\s*OpenBGI_MovieDecoder_t\s*;",
        clean_api,
        flags=re.DOTALL,
    )
    dec_body = dec_m.group(1) if dec_m else ""
    print("=== OpenBGI_MovieDecoder_t ===")
    print(dec_body.strip())
    print("=== end OpenBGI_MovieDecoder_t ===")

    frame_m = re.search(
        r"typedef\s+struct\s+[A-Za-z0-9_]*\s*\{([^}]*)\}\s*OpenBGI_Frame_t\s*;",
        clean_api,
        flags=re.DOTALL,
    )
    if frame_m:
        print("=== OpenBGI_Frame_t ===")
        print(frame_m.group(1).strip())
        print("=== end OpenBGI_Frame_t ===")

    # Print OPENBGI_EXPOSE_* and OPENBGI_CAP_* constants for CI visibility
    for kw in ("OPENBGI_EXPOSE_", "OPENBGI_CAP_"):
        matches = re.findall(rf"{kw}[A-Za-z0-9_]+(?:\s*=\s*[^,\n\}}]+)?", clean_api)
        if matches:
            print(f"generate_ffmovie_glue: {kw}* => " + ", ".join(matches[:16]))

    if not dec_field or not dec_body:
        raise SystemExit(
            f"ERROR: Could not locate OpenBGI_MovieDecoder_t (field={dec_field}, body_len={len(dec_body)}) in openbgi.h"
        )

    has_size = bool(re.search(r"\bsize\s*;", dec_body))
    has_user = bool(re.search(r"void\s*\*\s*user\s*;", dec_body))

    # Parse function-pointer fields inside OpenBGI_MovieDecoder_t
    fp_map = {}
    for fm in re.finditer(
        r"([^;{}]+?)\(\s*\*\s*([A-Za-z0-9_]+)\s*\)\s*\(([^)]*)\)\s*;",
        dec_body,
        flags=re.DOTALL,
    ):
        ret_t = " ".join(fm.group(1).split())
        fname = fm.group(2).strip()
        params = " ".join(fm.group(3).split())
        low = fname.lower()
        if "OpenBGI_MovieFile_t" in params or "open" in low:
            fp_map["open"] = fname
        elif "uint8_t" in params or "take" in low:
            fp_map["take"] = fname
        elif "int16_t" in params or "sample" in low:
            fp_map["samples"] = fname
        elif "frame" in low or ("int32_t" in ret_t and "int" in params):
            fp_map["frames"] = fname
        elif "close" in low or (ret_t == "void" and "void" in params):
            fp_map["close"] = fname

    print(f"generate_ffmovie_glue: OpenBGI_Host_t->{dec_field}, has_size={has_size}, has_user={has_user}, callbacks={fp_map}")
    missing = [k for k in ("open", "frames", "take", "samples", "close") if k not in fp_map]
    if missing:
        raise SystemExit(f"ERROR: Missing OpenBGI_MovieDecoder_t callbacks: {missing} (parsed={fp_map})")

    assigns = []
    if has_size:
        assigns.append("    s_ffmovie_dec.size = (uint32_t)sizeof(s_ffmovie_dec);")
    if has_user:
        assigns.append("    s_ffmovie_dec.user = NULL;")
    assigns.append(f"    s_ffmovie_dec.{fp_map['open']} = host_ffmovie_open;")
    assigns.append(f"    s_ffmovie_dec.{fp_map['frames']} = host_ffmovie_frames;")
    assigns.append(f"    s_ffmovie_dec.{fp_map['take']} = host_ffmovie_take;")
    assigns.append(f"    s_ffmovie_dec.{fp_map['samples']} = host_ffmovie_samples;")
    assigns.append(f"    s_ffmovie_dec.{fp_map['close']} = host_ffmovie_close;")
    assigns.append(f"    host->{dec_field} = &s_ffmovie_dec;")

    glue_code = f"""/* Auto-generated by scripts/patch_openbgi_1644.py (V30) from external/openbgi/include/openbgi_ffmovie.h */
#pragma once
#include <stdint.h>
#include <string.h>
#include "openbgi_ffmovie.h"

static int s_ffmovie_take_logged = 0;

static void *host_ffmovie_open(void *user, const OpenBGI_MovieFile_t *file, const char *path,
                               int w, int h, int audio, OpenBGI_MovieInfo_t *info) {{
    (void)user;
    host_log_printf("FFmpeg movie open: path='%s' target=%dx%d audio=%d",
                    path ? path : "(null)", w, h, audio);
    s_ffmovie_take_logged = 0;
    void *m = OpenBGI_FfMovieOpen(file, w, h, audio, info);
    host_log_printf("FFmpeg movie open -> %p", m);
    return m;
}}

static int32_t host_ffmovie_frames(void *user, void *movie, int *ended) {{
    (void)user;
    return OpenBGI_FfMovieFrames(movie, ended);
}}

static int host_ffmovie_take(void *user, void *movie, int32_t index, uint8_t *out) {{
    (void)user;
    int rc = OpenBGI_FfMovieTake(movie, index, out);
    if (!s_ffmovie_take_logged) {{
        s_ffmovie_take_logged = 1;
        host_log_printf("FFmpeg movie first take: movie=%p idx=%d rc=%d out=%p",
                        movie, (int)index, rc, (const void *)out);
    }}
    return rc;
}}

static int host_ffmovie_samples(void *user, void *movie, int16_t *out, int frames, int *ended) {{
    (void)user;
    return OpenBGI_FfMovieSamples(movie, out, frames, ended);
}}

static void host_ffmovie_close(void *user, void *movie) {{
    (void)user;
    host_log_printf("FFmpeg movie close: %p", movie);
    OpenBGI_FfMovieClose(movie);
}}

static inline void host_attach_ffmovie(OpenBGI_Host_t *host) {{
    static OpenBGI_MovieDecoder_t s_ffmovie_dec;
    memset(&s_ffmovie_dec, 0, sizeof(s_ffmovie_dec));
{chr(10).join(assigns)}
    const char *ver = OpenBGI_FfMovieVersion();
    host_log_printf("FFmpeg movie decoder attached -> host->{dec_field} (ver=%s, asf=%d wmv3=%d wmav2=%d mpeg=%d mpeg1=%d h264=%d)",
                    ver ? ver : "?",
                    OpenBGI_FfMovieHas("asf"),
                    OpenBGI_FfMovieHas("wmv3"),
                    OpenBGI_FfMovieHas("wmav2"),
                    OpenBGI_FfMovieHas("mpeg"),
                    OpenBGI_FfMovieHas("mpeg1video"),
                    OpenBGI_FfMovieHas("h264"));
}}
"""
    glue_out.write_text(glue_code, encoding="utf-8")
    print(f"generate_ffmovie_glue: wrote {glue_out} (wired OpenBGI_MovieDecoder_t -> host->{dec_field})")


def patch_movie_diagnostics(root: Path) -> None:
    """V29: Add clean runtime openbgi-movie: diagnostics in src/gfx/movie.c and src/movie/ffmovie.c
    so openbgi_crashlog.txt shows movie open/demux/codec results."""
    for rel in ("src/gfx/movie.c", "src/movie/ffmovie.c"):
        mp = root / rel
        if not mp.exists():
            continue
        ms = mp.read_text(encoding="utf-8")
        if "openbgi-movie:" in ms:
            continue
        if "#include <stdio.h>" not in ms:
            ms = "#include <stdio.h>\n" + ms

        count = 0
        for m in list(re.finditer(
            r"((?:static\s+)?(?:int|void|Movie_t\s*\*|void\s*\*)\s+([A-Za-z0-9_]*[Mm]ovie[A-Za-z0-9_]*)\s*\([^)]*const\s+char\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)[^)]*\)\s*\{)",
            ms,
        )):
            sig, fname, pname = m.group(1), m.group(2), m.group(3)
            hook = (
                sig
                + "\n\tfprintf(stderr, \"openbgi-movie: %s('%s')\\n\", \""
                + fname
                + "\", "
                + pname
                + " ? "
                + pname
                + " : \"(null)\"); fflush(stderr);\n"
            )
            ms = ms.replace(sig, hook, 1)
            count += 1
            print(f"patch_movie_diagnostics({rel}): hooked {fname}({pname})")

        for api in ["avformat_open_input", "avformat_find_stream_info", "avcodec_open2"]:
            pat = re.compile(rf"([ \t]*)([A-Za-z_][A-Za-z0-9_]*)\s*=\s*{api}\s*\(([^;]+)\);")
            def _repl_rc(mm: re.Match, api_name: str = api) -> str:
                indent, var, args = mm.group(1), mm.group(2), mm.group(3)
                return (
                    f"{indent}{var} = {api_name}({args});\n"
                    f"{indent}fprintf(stderr, \"openbgi-movie: {api_name} -> %d\\n\", (int){var}); fflush(stderr);"
                )
            ms, n = pat.subn(_repl_rc, ms)
            if n:
                print(f"patch_movie_diagnostics({rel}): instrumented {n}x {api}")
                count += n

        if count > 0:
            mp.write_text(ms, encoding="utf-8")



def patch_invalid_bitmap_guard(root: Path) -> None:
    """V34: Fix MSG_BMP2_INVALID / MSG_BMP_INVALID / MSG_BAD_BITMAP sprite crashes
    (e.g. SubaHibi bsctrl._bp $905C passing [3587, -1] / [3585, -1]):
    1. In src/gfx/sprite.c & src/gfx/mgr/sprites.c: when a sprite setter (90 56,
       90 57, 90 58, 90 59, 90 5C, 90 5D) references an empty bitmap slot,
       cleanly transition the sprite into the requested mode with a 0x0 empty
       footprint (or degrade an invalid secondary crossfade bmp2 to single-bitmap
       mode) and resort in the compositor so subsequent 91 38 ObjGetParam,
       90 20 / 90 28 tweens, and 91 55 mask links remain valid without ghosting.
    2. In src/vm/ops_gfx0.c: match the actual MSG_BMP2_INVALID / MSG_BMP_INVALID /
       MSG_BAD_BITMAP identifiers (defined in msg.h) on sprite setters, guard
       bmp == -1 against CheckBitmapNo, and log a throttled diagnostic instead
       of raising a fatal ScriptError modal dialog.
    3. In src/fs/loadfile.c: log any ArcReadDecoded failure so corrupt/truncated
       archive assets are immediately visible in openbgi_crashlog.txt."""

    # 1. src/gfx/sprite.c: clean mode initialization on unallocated sprite bitmap slots
    sp_p = root / "src/gfx/sprite.c"
    sp_s = sp_p.read_text(encoding="utf-8")
    if "/* V34 graceful empty-slot Sprite_SetProjected */" not in sp_s:
        old_plain = (
            "int Sprite_SetPlain(OpenBGI_t* o, Sprite_t* s, int bmp)\n"
            "{\n"
            "\tBmp_t b;\n"
            "\tif(!SpGetInfo(o, &b, bmp))\n"
            "\t\treturn (int)0x80000001;"
        )
        new_plain = (
            "int Sprite_SetPlain(OpenBGI_t* o, Sprite_t* s, int bmp)\n"
            "{\n"
            "\tBmp_t b;\n"
            "\tif(!SpGetInfo(o, &b, bmp))\n"
            "\t{\n"
            "\t\tSprite_DropCaches(s);\n"
            "\t\ts->mode = 0;\n"
            "\t\ts->bmp1 = -1;\n"
            "\t\ts->gen1 = -1;\n"
            "\t\ts->levelRoute = -1;\n"
            "\t\ts->obj.vt->setSize(o, &s->obj, 0, 0);\n"
            "\t\treturn (int)0x80000001;\n"
            "\t}"
        )
        if old_plain not in sp_s:
            raise RuntimeError("Sprite_SetPlain head not found in sprite.c")
        sp_s = sp_s.replace(old_plain, new_plain, 1)

        old_xform = (
            "\tint32_t ox16 = (int32_t)((uint32_t)ox << 16), oy16 = (int32_t)((uint32_t)oy << 16);\n"
            "\tif(!SpGetInfo(o, &b, bmp))\n"
            "\t\treturn (int)0x80000001;"
        )
        new_xform = (
            "\tint32_t ox16 = (int32_t)((uint32_t)ox << 16), oy16 = (int32_t)((uint32_t)oy << 16);\n"
            "\tif(!SpGetInfo(o, &b, bmp))\n"
            "\t{\n"
            "\t\tSprite_DropCaches(s);\n"
            "\t\ts->mode = 2;\n"
            "\t\ts->zoomX = s->zoomY = 0x10000;\n"
            "\t\ts->bmp1 = -1;\n"
            "\t\ts->gen1 = -1;\n"
            "\t\ts->sy = sy;\n"
            "\t\ts->sx = sx;\n"
            "\t\ts->angle = angle;\n"
            "\t\ts->curOx = ox16;\n"
            "\t\ts->curOy = oy16;\n"
            "\t\ts->curSy = sy;\n"
            "\t\ts->curSx = sx;\n"
            "\t\ts->curAngle = angle;\n"
            "\t\ts->smooth = smooth;\n"
            "\t\ts->anchorX = 0;\n"
            "\t\ts->anchorY = 0;\n"
            "\t\ts->outH = 0;\n"
            "\t\ts->outW = 0;\n"
            "\t\ts->levelRoute = -1;\n"
            "\t\ts->ox = ox16;\n"
            "\t\ts->oy = oy16;\n"
            "\t\ts->obj.vt->setSize(o, &s->obj, 0, 0);\n"
            "\t\treturn (int)0x80000001;\n"
            "\t}"
        )
        if old_xform not in sp_s:
            raise RuntimeError("Sprite_SetTransform head not found in sprite.c")
        sp_s = sp_s.replace(old_xform, new_xform, 1)

        old_blend = (
            "int Sprite_SetBlend(OpenBGI_t* o, Sprite_t* s, int bmp1, int bmp2, int mixRatio, int levelRoute)\n"
            "{\n"
            "\tBmp_t a, b;\n"
            "\tif(!SpGetInfo(o, &a, bmp1))\n"
            "\t\treturn (int)0x80000001;\n"
            "\tif(!SpGetInfo(o, &b, bmp2))\n"
            "\t\treturn (int)0x80000002;"
        )
        new_blend = (
            "int Sprite_SetBlend(OpenBGI_t* o, Sprite_t* s, int bmp1, int bmp2, int mixRatio, int levelRoute)\n"
            "{\n"
            "\tBmp_t a, b;\n"
            "\tif(!SpGetInfo(o, &a, bmp1))\n"
            "\t{\n"
            "\t\tif(SpGetInfo(o, &b, bmp2))\n"
            "\t\t{\n"
            "\t\t\tSprite_SetPlain(o, s, bmp2);\n"
            "\t\t\treturn 0;\n"
            "\t\t}\n"
            "\t\tSprite_DropCaches(s);\n"
            "\t\ts->mode = 0;\n"
            "\t\ts->bmp1 = -1;\n"
            "\t\ts->gen1 = -1;\n"
            "\t\ts->levelRoute = -1;\n"
            "\t\ts->obj.vt->setSize(o, &s->obj, 0, 0);\n"
            "\t\treturn (int)0x80000001;\n"
            "\t}\n"
            "\tif(!SpGetInfo(o, &b, bmp2))\n"
            "\t{\n"
            "\t\tSprite_SetPlain(o, s, bmp1);\n"
            "\t\treturn 0;\n"
            "\t}"
        )
        if old_blend not in sp_s:
            raise RuntimeError("Sprite_SetBlend head not found in sprite.c")
        sp_s = sp_s.replace(old_blend, new_blend, 1)

        old_proj = (
            "\tint32_t ox16 = (int32_t)((uint32_t)ox << 16), oy16 = (int32_t)((uint32_t)oy << 16);\n"
            "\tif(!SpGetInfo(o, &a, bmp1))\n"
            "\t\treturn (int)0x80000001;\n"
            "\tif(hasB)\n"
            "\t{\n"
            "\t\tif(!SpGetInfo(o, &b, bmp2))\n"
            "\t\t\treturn (int)0x80000002;\n"
            "\t\tif(a.w != b.w || a.h != b.h || a.mode != b.mode)\n"
            "\t\t\treturn (int)0x80000003;\n"
            "\t}"
        )
        new_proj = (
            "\t/* V34 graceful empty-slot Sprite_SetProjected */\n"
            "\tint32_t ox16 = (int32_t)((uint32_t)ox << 16), oy16 = (int32_t)((uint32_t)oy << 16);\n"
            "\tif(!SpGetInfo(o, &a, bmp1))\n"
            "\t{\n"
            "\t\tint32_t fpEmpty[4], scaleEmpty;\n"
            "\t\tDispObj_EffFixedPos(o, &s->obj, fpEmpty);\n"
            "\t\tProjectScale(&scaleEmpty, fpEmpty[2], s->obj.noPerspective ? 0 : projDist);\n"
            "\t\tSprite_DropCaches(s);\n"
            "\t\ts->mode = 5;\n"
            "\t\ts->zoomX = s->zoomY = 0x10000;\n"
            "\t\ts->bmp1 = -1;\n"
            "\t\ts->bmp2 = -1;\n"
            "\t\ts->gen1 = -1;\n"
            "\t\ts->gen2 = 0;\n"
            "\t\ts->mixRatio = 0;\n"
            "\t\ts->levelRoute = -1;\n"
            "\t\ts->angle = angle;\n"
            "\t\ts->sx = s->sy = scaleEmpty;\n"
            "\t\ts->smooth = smooth;\n"
            "\t\ts->projDist = projDist;\n"
            "\t\ts->projPos = projPos;\n"
            "\t\ts->curAngle = angle;\n"
            "\t\ts->curOx = ox16;\n"
            "\t\ts->curOy = oy16;\n"
            "\t\ts->curSx = s->curSy = scaleEmpty;\n"
            "\t\ts->outW = 0;\n"
            "\t\ts->outH = 0;\n"
            "\t\ts->anchorX = 0;\n"
            "\t\ts->anchorY = 0;\n"
            "\t\ts->ox = ox16;\n"
            "\t\ts->oy = oy16;\n"
            "\t\tSprite_ProjectPosition(o, s);\n"
            "\t\ts->obj.vt->setSize(o, &s->obj, 0, 0);\n"
            "\t\treturn (int)0x80000001;\n"
            "\t}\n"
            "\tif(hasB)\n"
            "\t{\n"
            "\t\tif(!SpGetInfo(o, &b, bmp2))\n"
            "\t\t{\n"
            "\t\t\thasB = 0;\n"
            "\t\t\tbmp2 = -1;\n"
            "\t\t}\n"
            "\t\telse if(a.w != b.w || a.h != b.h || a.mode != b.mode)\n"
            "\t\t\treturn (int)0x80000003;\n"
            "\t}"
        )
        if old_proj not in sp_s:
            raise RuntimeError("Sprite_SetProjected head not found in sprite.c")
        sp_s = sp_s.replace(old_proj, new_proj, 1)
        sp_p.write_text(sp_s, encoding="utf-8")

    # 2. src/gfx/mgr/sprites.c: keep compositor sort order valid when Sprite_Set* sets an empty sprite
    mgr_p = root / "src/gfx/mgr/sprites.c"
    mgr_s = mgr_p.read_text(encoding="utf-8")
    if "/* V34 resort empty sprite */" not in mgr_s:
        old_ms = (
            "\tif(r == 0)\n"
            "\t\treturn SpriteSetDone(o, g, obj);\n"
            "\tif(r == 0x80000001u || r == 0x80000002u)\n"
            "\t\treturn 1;"
        )
        new_ms = (
            "\tif(r == 0)\n"
            "\t\treturn SpriteSetDone(o, g, obj);\n"
            "\tif(r == 0x80000001u || r == 0x80000002u)\n"
            "\t{\n"
            "\t\t/* V34 resort empty sprite */\n"
            "\t\tCompositor_Resort(o, g->comp, obj);\n"
            "\t\treturn 1;\n"
            "\t}"
        )
        if mgr_s.count(old_ms) < 2:
            raise RuntimeError("Expected Gfx_SpriteSetBlend & Gfx_SpriteSetProjected blocks in sprites.c")
        mgr_s = mgr_s.replace(old_ms, new_ms)

        old_ms1 = (
            "\tr = (uint32_t)Sprite_SetTransformEx(o, (Sprite_t*)obj, x, y, bmp, ox, oy, angle, sx, sy, smooth, effect, level, prio);\n"
            "\tif(r == 0)\n"
            "\t\treturn SpriteSetDone(o, g, obj);\n"
            "\tif(r == 0x80000001u)\n"
            "\t\treturn 1;"
        )
        new_ms1 = (
            "\tr = (uint32_t)Sprite_SetTransformEx(o, (Sprite_t*)obj, x, y, bmp, ox, oy, angle, sx, sy, smooth, effect, level, prio);\n"
            "\tif(r == 0)\n"
            "\t\treturn SpriteSetDone(o, g, obj);\n"
            "\tif(r == 0x80000001u)\n"
            "\t{\n"
            "\t\tCompositor_Resort(o, g->comp, obj);\n"
            "\t\treturn 1;\n"
            "\t}"
        )
        if old_ms1 not in mgr_s:
            raise RuntimeError("Gfx_SpriteSetTransform block not found in sprites.c")
        mgr_s = mgr_s.replace(old_ms1, new_ms1, 1)
        mgr_p.write_text(mgr_s, encoding="utf-8")

    # 3. src/vm/ops_gfx0.c: replace fatal MSG_BMP2_INVALID / sprite MSG_BMP_INVALID / MSG_BAD_BITMAP with throttled warnings
    g0_p = root / "src/vm/ops_gfx0.c"
    g0_s = g0_p.read_text(encoding="utf-8")
    if "Gfx0_WarnInvalidBmp(" not in g0_s:
        if "#include <stdio.h>" not in g0_s:
            g0_s = "#include <stdio.h>\n" + g0_s

        helper_target = "// -------------------------------------------------------------------------\n// 90 50 .. 90 5C : sprites"
        helper_repl = (
            "static void Gfx0_WarnInvalidBmp(const char* opName, int b1, int b2)\n"
            "{\n"
            "\tstatic int s_warnCount = 0;\n"
            "\tif(s_warnCount < 64)\n"
            "\t{\n"
            "\t\ts_warnCount++;\n"
            "\t\tfprintf(stderr, \"openbgi-gfx: %s ignoring unallocated bitmap [%d, %d] (warn %d/64)\\n\", opName, b1, b2, s_warnCount);\n"
            "\t\tfflush(stderr);\n"
            "\t}\n"
            "}\n\n"
            + helper_target
        )
        if helper_target not in g0_s:
            raise RuntimeError("Sprite section header not found in ops_gfx0.c")
        g0_s = g0_s.replace(helper_target, helper_repl, 1)

        replacements = [
            (
                "\tCheckEffectMode(o, effect, t);\n"
                "\tCheckBitmapNo(o, bmp, t);\n"
                "\tswitch(GfxCall_SpriteSet(o, h, x, y, bmp, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: GFX_ERROR(o, t, MSG_BMP_INVALID, bmp); break;",
                "\tCheckEffectMode(o, effect, t);\n"
                "\tif(bmp != -1)\n"
                "\t\tCheckBitmapNo(o, bmp, t);\n"
                "\tswitch(GfxCall_SpriteSet(o, h, x, y, bmp, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: Gfx0_WarnInvalidBmp(\"90 56 SpriteSet\", bmp, -1); break;",
            ),
            (
                "\tCheckBitmapNo(o, bmp, t);\n"
                "\tswitch(GfxCall_SpriteChangeBitmap(o, h, bmp))\n"
                "\t{\n"
                "\t\tcase 1: GFX_ERROR(o, t, MSG_BMP_INVALID, bmp); break;",
                "\tif(bmp != -1)\n"
                "\t\tCheckBitmapNo(o, bmp, t);\n"
                "\tswitch(GfxCall_SpriteChangeBitmap(o, h, bmp))\n"
                "\t{\n"
                "\t\tcase 1: Gfx0_WarnInvalidBmp(\"90 57 SpriteChangeBitmap\", bmp, -1); break;",
            ),
            (
                "\tCheckBitmapNo(o, bmp1, t);\n"
                "\tCheckBitmapNo(o, bmp2, t);\n"
                "\tCheckMixRatio(o, mixRatio, t);\n"
                "\tCheckTransparency(o, level, t);\n"
                "\tCheckPriority(o, prio, t);\n"
                "\tswitch(GfxCall_SpriteSetBlend(o, h, x, y, bmp1, bmp2, (int)mixRatio, (int)level, (int)prio, levelRoute))\n"
                "\t{\n"
                "\t\tcase 1: GFX_ERROR(o, t, MSG_BMP2_INVALID, bmp1, bmp2); break;",
                "\tif(bmp1 != -1)\n"
                "\t\tCheckBitmapNo(o, bmp1, t);\n"
                "\tif(bmp2 != -1)\n"
                "\t\tCheckBitmapNo(o, bmp2, t);\n"
                "\tCheckMixRatio(o, mixRatio, t);\n"
                "\tCheckTransparency(o, level, t);\n"
                "\tCheckPriority(o, prio, t);\n"
                "\tswitch(GfxCall_SpriteSetBlend(o, h, x, y, bmp1, bmp2, (int)mixRatio, (int)level, (int)prio, levelRoute))\n"
                "\t{\n"
                "\t\tcase 1: Gfx0_WarnInvalidBmp(\"90 58 SpriteSetBlend\", bmp1, bmp2); break;",
            ),
            (
                "\tswitch(GfxCall_SpriteSetTransform(o, h, x, y, bmp, ox, oy, angle, sx, sy, smooth, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: GFX_ERROR(o, t, MSG_BAD_BITMAP, bmp); break;",
                "\tswitch(GfxCall_SpriteSetTransform(o, h, x, y, bmp, ox, oy, angle, sx, sy, smooth, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: Gfx0_WarnInvalidBmp(\"90 59 SpriteSetTransform\", bmp, -1); break;",
            ),
            (
                "\tswitch(GfxCall_SpriteSetWipe(o, h, x, y, bmp, gray, wipeMode, (int)progress, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: GFX_ERROR(o, t, MSG_BMP2_INVALID, bmp, gray); break;",
                "\tswitch(GfxCall_SpriteSetWipe(o, h, x, y, bmp, gray, wipeMode, (int)progress, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: Gfx0_WarnInvalidBmp(\"90 5A SpriteSetWipe\", bmp, gray); break;",
            ),
            (
                "\tCheckBitmapNo(o, bmp1, t);\n"
                "\tCheckMixRatio(o, mixRatio, t);\n"
                "\tCheckEffectMode(o, effect, t);\n"
                "\tCheckAlpha(o, level, t);\n"
                "\tCheckPriority(o, prio, t);\n"
                "\tswitch(GfxCall_SpriteSetProjected(o, h, fx, fy, fz, bmp1, bmp2, (int)mixRatio, levelRoute, ox, oy, angle, projDist,\n"
                "\t\tprojPos, smooth, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: GFX_ERROR(o, t, MSG_BMP2_INVALID, bmp1, bmp2); break;",
                "\tif(bmp1 != -1)\n"
                "\t\tCheckBitmapNo(o, bmp1, t);\n"
                "\tCheckMixRatio(o, mixRatio, t);\n"
                "\tCheckEffectMode(o, effect, t);\n"
                "\tCheckAlpha(o, level, t);\n"
                "\tCheckPriority(o, prio, t);\n"
                "\tswitch(GfxCall_SpriteSetProjected(o, h, fx, fy, fz, bmp1, bmp2, (int)mixRatio, levelRoute, ox, oy, angle, projDist,\n"
                "\t\tprojPos, smooth, (int)effect, (int)level, (int)prio))\n"
                "\t{\n"
                "\t\tcase 1: Gfx0_WarnInvalidBmp(\"90 5C/5D SpriteSetProjected\", bmp1, bmp2); break;",
            ),
        ]
        patched_sites = 0
        for old_blk, new_blk in replacements:
            cnt = g0_s.count(old_blk)
            if cnt == 0:
                raise RuntimeError(f"Sprite block not found in ops_gfx0.c: {old_blk.splitlines()[0]}")
            g0_s = g0_s.replace(old_blk, new_blk)
            patched_sites += cnt
        g0_p.write_text(g0_s, encoding="utf-8")
        print(f"patch_invalid_bitmap_guard: patched {patched_sites} sprite setter sites in src/vm/ops_gfx0.c")

    # 4. src/fs/loadfile.c: log decode / limit errors in ArcReadDecoded for crashlog visibility
    lf_p = root / "src/fs/loadfile.c"
    lf_s = lf_p.read_text(encoding="utf-8")
    if "openbgi-load: ArcReadDecoded failed" not in lf_s:
        if "#include <stdio.h>" not in lf_s:
            lf_s = "#include <stdio.h>\n" + lf_s
        old_ret = "\treturn r == 0 ? out : kCodes[r];\n}"
        new_ret = (
            "\tif(r == 5 || r == 6)\n"
            "\t{\n"
            "\t\tfprintf(stderr, \"openbgi-load: ArcReadDecoded failed (r=%d, size=%u) for '%s' in '%s'\\n\", r, (unsigned)n, name ? name : \"?\", path ? path : \"?\");\n"
            "\t\tfflush(stderr);\n"
            "\t}\n"
            "\treturn r == 0 ? out : kCodes[r];\n}"
        )
        if old_ret not in lf_s:
            raise RuntimeError("ArcReadDecoded return tail not found in loadfile.c")
        lf_p.write_text(lf_s.replace(old_ret, new_ret, 1), encoding="utf-8")



    # 5. Guard "The specified copy source bitmap [ %d ] is invalid" (e.g. 91 1F) so missing sprites don't abort the VM
    copy_macros = []
    for hp in (root / "src").rglob("*.h"):
        ht = hp.read_text(encoding="utf-8", errors="ignore")
        for m in re.finditer(r'^\s*#define\s+(MSG_\w+)\s+.*"The specified copy source bitmap', ht, re.M):
            copy_macros.append(m.group(1))
    if copy_macros:
        macro_alt = "|".join(re.escape(x) for x in sorted(set(copy_macros)))
        pat = re.compile(rf'GFX_ERROR\s*\(\s*(?:{macro_alt})\s*,([^;]*?)\)\s*;')
        n_copy = 0
        for cp in (root / "src/vm").glob("ops_gfx*.c"):
            cs = cp.read_text(encoding="utf-8")
            if "openbgi-gfx: copy src invalid" in cs:
                continue
            def _repl_copy(m):
                nonlocal n_copy
                n_copy += 1
                return (
                    f'{{ static int _cw = 0; if (_cw < 64) {{ _cw++; '
                    f'fprintf(stderr, "openbgi-gfx: copy src invalid (warn %d/64)\\n", _cw); '
                    f'fflush(stderr); }} return 0; }}'
                )
            ncs = pat.sub(_repl_copy, cs)
            if ncs != cs:
                if "#include <stdio.h>" not in ncs:
                    ncs = "#include <stdio.h>\n" + ncs
                cp.write_text(ncs, encoding="utf-8")
        if n_copy:
            print(f"patch_invalid_bitmap_guard: guarded {n_copy} copy-source bitmap error site(s) ({copy_macros})")


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} <openbgi_dir>")
    root = Path(sys.argv[1])
    patch_version_h(root)
    patch_version_c(root)
    patch_opset_c(root)
    patch_detect_c(root)
    patch_text_c(root)
    patch_ops_gfx0_c(root)
    patch_ops_gfx1_c(root)
    patch_ops_gfx2_c(root)
    patch_layout_common_c(root)
    patch_posix_paths(root)
    patch_font_and_touch(root)
    patch_font_cache(root)
    patch_sound_streaming(root)
    patch_arc_cache(root)
    patch_blit_divfree(root)
    patch_parallel_compositor(root)
    patch_engine_detect(root)
    patch_ops_sys_c(root)
    patch_openbgi_makefile(root)
    patch_v15_loader_and_codecs(root)
    patch_v15_fast_blitters_and_glyphs(root)
    patch_v15_lockfree_and_modes(root)
    patch_cursor_hide_preserve_pos(root)
    generate_ffmovie_glue(root)
    patch_movie_diagnostics(root)
    patch_invalid_bitmap_guard(root)
    print(f"Patched OpenBGI 1.644 + Switch V34 fixes & ultra-performance optimizations in {root}")


if __name__ == "__main__":
    main()
