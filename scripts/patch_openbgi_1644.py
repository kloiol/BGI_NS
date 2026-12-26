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
        " * Dilate src (PM_ARGB32) alpha by box radius (1..3) into a new PM_GRAY8\n"
        " * bitmap (src.w + 16) x (src.h + 16) centered at (8, 8), then erase the\n"
        " * interior using src alpha (outline / glow mask). */\n"
        "static int Opcode_Gfx2_AlphaDilate(OpenBGI_t* o, Thread_t* t)\n"
        "{\n"
        "\tint radius = (int)Thread_Pop(t);\n"
        "\tint srcNo = (int)Thread_Pop(t);\n"
        "\tint dstNo = (int)Thread_Pop(t);\n"
        "\tBmp_t src, dst;\n"
        "\tuint8_t* alphaBuf = NULL;\n"
        "\tuint8_t* padRow = NULL;\n"
        "\tuint16_t* scratch16 = NULL;\n"
        "\tuint16_t *ring, *curRow, *colAcc;\n"
        "\tint w, h, win, outW, minY, maxY, x, y, uy, k, slot;\n"
        "\tif(radius < 1 || radius > 3)\n"
        "\t\treturn 0;\n"
        "\tif(!BmpMgr_GetInfo(o->gfx.bmpMgr, &src, srcNo) || src.mode != PM_ARGB32 || !src.pixels || src.w <= 0 || src.h <= 0)\n"
        "\t\treturn 0;\n"
        "\tw = src.w;\n"
        "\th = src.h;\n"
        "\talphaBuf = (uint8_t*)BGI_Alloc((size_t)w * (size_t)h);\n"
        "\tminY = h;\n"
        "\tmaxY = -1;\n"
        "\tfor(y = 0; y < h; y++)\n"
        "\t{\n"
        "\t\tconst uint32_t* srow = (const uint32_t*)(src.pixels + (size_t)y * (size_t)src.pitch);\n"
        "\t\tuint8_t* arow = alphaBuf + (size_t)y * (size_t)w;\n"
        "\t\tuint32_t rowOr = 0;\n"
        "\t\tfor(x = 0; x < w; x++)\n"
        "\t\t{\n"
        "\t\t\tuint32_t a = srow[x] >> 24;\n"
        "\t\t\tarow[x] = (uint8_t)a;\n"
        "\t\t\trowOr |= a;\n"
        "\t\t}\n"
        "\t\tif(rowOr)\n"
        "\t\t{\n"
        "\t\t\tif(y < minY)\n"
        "\t\t\t\tminY = y;\n"
        "\t\t\tmaxY = y;\n"
        "\t\t}\n"
        "\t}\n"
        "\tif(!BmpMgr_Create(o->gfx.bmpMgr, dstNo, w + 16, h + 16, PM_GRAY8) ||\n"
        "\t   !BmpMgr_GetInfo(o->gfx.bmpMgr, &dst, dstNo) || !dst.pixels)\n"
        "\t{\n"
        "\t\tBGI_Free(alphaBuf);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tmemset(dst.pixels, 0, (size_t)dst.pitch * (size_t)dst.h);\n"
        "\tif(minY > maxY)\n"
        "\t{\n"
        "\t\tBGI_Free(alphaBuf);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\twin = 2 * radius + 1;\n"
        "\toutW = w + 2 * radius;\n"
        "\tpadRow = (uint8_t*)BGI_Calloc((size_t)w + (size_t)(4 * radius + 2));\n"
        "\tscratch16 = (uint16_t*)BGI_Calloc((size_t)(win + 2) * (size_t)outW * sizeof(uint16_t));\n"
        "\tring = scratch16;\n"
        "\tcurRow = scratch16 + (size_t)win * (size_t)outW;\n"
        "\tcolAcc = curRow + (size_t)outW;\n"
        "\tslot = 0;\n"
        "\tfor(uy = minY - radius; uy <= maxY + radius; uy++)\n"
        "\t{\n"
        "\t\tint syIn = uy + radius;\n"
        "\t\tuint16_t* slotRow = ring + (size_t)slot * (size_t)outW;\n"
        "\t\tuint8_t* drow = dst.pixels + (size_t)(uy + 8) * (size_t)dst.pitch + (size_t)(8 - radius);\n"
        "\t\tif(syIn >= minY && syIn <= maxY)\n"
        "\t\t{\n"
        "\t\t\tuint16_t acc = 0;\n"
        "\t\t\tmemcpy(padRow + 2 * radius, alphaBuf + (size_t)syIn * (size_t)w, (size_t)w);\n"
        "\t\t\tfor(k = 0; k < win; k++)\n"
        "\t\t\t\tacc = (uint16_t)(acc + padRow[k]);\n"
        "\t\t\tfor(x = 0; x < outW; x++)\n"
        "\t\t\t{\n"
        "\t\t\t\tcurRow[x] = acc;\n"
        "\t\t\t\tacc = (uint16_t)(acc + padRow[x + win] - padRow[x]);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t\telse\n"
        "\t\t{\n"
        "\t\t\tmemset(curRow, 0, (size_t)outW * sizeof(uint16_t));\n"
        "\t\t}\n"
        "\t\tfor(x = 0; x < outW; x++)\n"
        "\t\t{\n"
        "\t\t\tuint16_t v = (uint16_t)(colAcc[x] + curRow[x] - slotRow[x]);\n"
        "\t\t\tcolAcc[x] = v;\n"
        "\t\t\tslotRow[x] = curRow[x];\n"
        "\t\t\tdrow[x] = (uint8_t)(v > 255 ? 255 : (int)v);\n"
        "\t\t}\n"
        "\t\tif(uy >= minY && uy <= maxY)\n"
        "\t\t{\n"
        "\t\t\tconst uint8_t* arow = alphaBuf + (size_t)uy * (size_t)w;\n"
        "\t\t\tuint8_t* erow = drow + radius;\n"
        "\t\t\tfor(x = 0; x < w; x++)\n"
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
        "\tBGI_Free(scratch16);\n"
        "\tBGI_Free(padRow);\n"
        "\tBGI_Free(alphaBuf);\n"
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
    """P0: Skip unity-gain double conversion in Wm_ApplyGain, stream character
    voice SE Vorbis clips incrementally instead of synchronous whole-file
    decoding on the main thread, smooth Voice_Pump chunk sizes, and read .arc
    audio headers in one bulk Fs_FileRead."""
    # 1. src/snd/bw/pcm.c: unity gain fast-path + Q15 fixed-point scaling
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

    # 2. src/snd/wm/se.c: stream Vorbis SE clips (> 0.5 s, rate == 1.0, fadeInMs == 0)
    se_p = root / "src/snd/wm/se.c"
    se_s = se_p.read_text(encoding="utf-8")
    if "streamSe" not in se_s:
        old_se = (
            "\t\tsrc = WmSource_FromMemory(bwFile, hdr->headerSize + hdr->dataSize);\n"
            "\t\ts = WmStream_Open(o, src, gain, 1, &err);"
        )
        new_se = (
            "\t\t{\n"
            "\t\t\tint streamSe = (hdr->codec == BW_CODEC_VORBIS && fadeInMs <= 0 && rate == 1.0 && hdr->rate > 0 && hdr->frames > hdr->rate / 2);\n"
            "\t\t\tsrc = WmSource_FromMemory(bwFile, hdr->headerSize + hdr->dataSize);\n"
            "\t\t\ts = WmStream_Open(o, src, gain, !streamSe, &err);\n"
            "\t\t}"
        )
        if old_se not in se_s:
            raise RuntimeError("WmStream_Open call not found in se.c")
        se_p.write_text(se_s.replace(old_se, new_se, 1), encoding="utf-8")

    # 3. src/snd/wm/voice.c: support ring-buffered SE streams and cap per-tick Voice_Pump work
    vc_p = root / "src/snd/wm/voice.c"
    vc_s = vc_p.read_text(encoding="utf-8")
    if "Voice_IsStreamed" not in vc_s:
        old_attach = (
            "\tif(v->isBgm)\n"
            "\t{\n"
            "\t\tBGI_Free(v->ring);\n"
            "\t\tv->ringFrames = v->rate * WM_RING_SECONDS;\n"
            "\t\tv->ring = (int16_t*)BGI_Alloc((size_t)v->ringFrames * v->channels * sizeof(int16_t));\n"
            "\t\tv->ringRead = v->ringCount = 0;\n"
            "\t\tv->done = 0;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tv->samples = WmStream_Samples(s);\n"
            "\t\tv->frames = WmStream_Frames(s);\n"
            "\t}"
        )
        new_attach = (
            "\tif(v->isBgm || WmStream_Samples(s) == NULL)\n"
            "\t{\n"
            "\t\tuint32_t secs = v->isBgm ? WM_RING_SECONDS : 1u;\n"
            "\t\tBGI_Free(v->ring);\n"
            "\t\tv->samples = NULL;\n"
            "\t\tv->frames = v->isBgm ? 0u : WmStream_Frames(s);\n"
            "\t\tv->ringFrames = v->rate * secs;\n"
            "\t\tif(v->ringFrames < 4096u)\n"
            "\t\t\tv->ringFrames = 4096u;\n"
            "\t\tv->ring = (int16_t*)BGI_Alloc((size_t)v->ringFrames * v->channels * sizeof(int16_t));\n"
            "\t\tv->ringRead = v->ringCount = 0;\n"
            "\t\tv->done = 0;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tBGI_Free(v->ring);\n"
            "\t\tv->ring = NULL;\n"
            "\t\tv->ringFrames = v->ringRead = v->ringCount = 0;\n"
            "\t\tv->samples = WmStream_Samples(s);\n"
            "\t\tv->frames = WmStream_Frames(s);\n"
            "\t}"
        )
        if old_attach not in vc_s:
            raise RuntimeError("Voice_Attach ring block not found in voice.c")
        vc_s = vc_s.replace(old_attach, new_attach, 1)

        old_stop = (
            "\tif(v->isBgm)\n"
            "\t{\n"
            "\t\tv->ringRead = v->ringCount = 0;\n"
            "\t\tv->done = 0;\n"
            "\t}"
        )
        new_stop = (
            "\tif(v->ring)\n"
            "\t{\n"
            "\t\tv->ringRead = v->ringCount = 0;\n"
            "\t\tv->done = 0;\n"
            "\t}"
        )
        if old_stop not in vc_s:
            raise RuntimeError("Voice_Stop block not found in voice.c")
        vc_s = vc_s.replace(old_stop, new_stop, 1)

        old_pump_and_mix = (
            "void Voice_Pump(OpenBGI_t* o, Voice_t* v)\n"
            "{\n"
            "\tuint32_t half = v->rate / 2;\n"
            "\twhile(!v->done && v->ringFrames - v->ringCount > half)\n"
            "\t{\n"
            "\t\tuint32_t want = half, got = 0;\n"
            "\t\twhile(got < want)\n"
            "\t\t{\n"
            "\t\t\tuint32_t w = v->ringRead + v->ringCount;\n"
            "\t\t\tuint32_t n = want - got, space;\n"
            "\t\t\tuint32_t r;\n"
            "\t\t\tif(w >= v->ringFrames)\n"
            "\t\t\t\tw -= v->ringFrames;\n"
            "\t\t\tspace = v->ringFrames - w; // contiguous frames to the end of the ring\n"
            "\t\t\tif(n > space)\n"
            "\t\t\t\tn = space;\n"
            "\t\t\tr = WmStream_Decode(v->stream, v->ring + (size_t)w * v->channels, n);\n"
            "\t\t\tv->ringCount += r;\n"
            "\t\t\tgot += r;\n"
            "\t\t\tif(r != n)\n"
            "\t\t\t{\n"
            "\t\t\t\tif(WmStream_Continues(v->stream))\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tWmStream_Restart(o, v->stream);\n"
            "\t\t\t\t\tSND_DEBUG(o, \"music channel %d restarts (loop %d)\\n\", (int)(v - o->snd.bgmVoices), WmStream_LoopCount(o, v->stream) + 1);\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tSND_DEBUG(o, \"music channel %d reached its end\\n\", (int)(v - o->snd.bgmVoices));\n"
            "\t\t\t\tv->done = 1;\n"
            "\t\t\t\tbreak;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}\n"
            "\n"
            "// ---- the mixer ---------------------------------------------------------------------------------\n"
            "\n"
            "/* one source frame at `index` of a voice into *l, *r (effects: the\n"
            " * sample array; music: the ring, counted from its read end); 0 past the\n"
            " * end */\n"
            "static int Voice_Frame(const Voice_t* v, uint32_t index, int16_t* l, int16_t* r)\n"
            "{\n"
            "\tconst int16_t* p;\n"
            "\tif(v->isBgm)\n"
            "\t{\n"
            "\t\tuint32_t i;\n"
            "\t\tif(index >= v->ringCount)\n"
            "\t\t\treturn 0;\n"
            "\t\ti = v->ringRead + index;\n"
            "\t\tif(i >= v->ringFrames)\n"
            "\t\t\ti -= v->ringFrames;\n"
            "\t\tp = v->ring + (size_t)i * v->channels;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tif(index >= v->frames)\n"
            "\t\t\treturn 0;\n"
            "\t\tp = v->samples + (size_t)index * v->channels;\n"
            "\t}\n"
            "\t*l = p[0];\n"
            "\t*r = v->channels == 2 ? p[1] : p[0];\n"
            "\treturn 1;\n"
            "}\n"
            "\n"
            "/* mix `frames` output frames of one voice into the 32-bit stereo\n"
            " * accumulator, resampling to the mixer's rate by linear interpolation;\n"
            " * an effect that runs out stops and rewinds itself, music stops once the\n"
            " * pump has found the end and the ring is empty */\n"
            "static void Voice_Mix(OpenBGI_t* o, Voice_t* v, int32_t* acc, int frames)\n"
            "{\n"
            "\tuint32_t step = (uint32_t)(((uint64_t)v->rate << 16) / WM_MIX_RATE); // source frames per output frame, 16.16\n"
            "\tint i;\n"
            "\tif(!v->playing || !v->stream)\n"
            "\t\treturn;\n"
            "\tif(v->isBgm)\n"
            "\t\tVoice_Pump(o, v);\n"
            "\tfor(i = 0; i < frames; i++)\n"
            "\t{\n"
            "\t\tint16_t l0, r0, l1, r1;\n"
            "\t\tint32_t l, r, frac = (int32_t)(v->posFrac >> 8); // 0 .. 255\n"
            "\t\tuint32_t idx = v->isBgm ? 0 : v->pos;            // music is consumed from the ring's read end\n"
            "\t\tif(!Voice_Frame(v, idx, &l0, &r0))\n"
            "\t\t{ // nothing to play: an effect has ended, music either waits for the pump or has ended\n"
            "\t\t\tif(!v->isBgm)\n"
            "\t\t\t{\n"
            "\t\t\t\tv->playing = 0;\n"
            "\t\t\t\tv->pos = v->posFrac = 0; // the buffer's play cursor is back at the start\n"
            "\t\t\t\tWmStream_Rewind(v->stream);\n"
            "\t\t\t}\n"
            "\t\t\telse if(v->done)\n"
            "\t\t\t\tv->playing = 0;\n"
            "\t\t\treturn;\n"
            "\t\t}\n"
            "\t\tif(!Voice_Frame(v, idx + 1, &l1, &r1))\n"
            "\t\t\tl1 = l0, r1 = r0;\n"
            "\t\t// linear interpolation towards the next source frame\n"
            "\t\tl = l0 + ((((int32_t)l1 - l0) * frac) >> 8);\n"
            "\t\tr = r0 + ((((int32_t)r1 - r0) * frac) >> 8);\n"
            "\t\tacc[i * 2] += (int32_t)(l * v->gainL);\n"
            "\t\tacc[i * 2 + 1] += (int32_t)(r * v->gainR);\n"
            "\t\tv->posFrac += step;\n"
            "\t\twhile(v->posFrac >= 0x10000)\n"
            "\t\t{ // advance the source position: an effect by index, music by consuming the ring\n"
            "\t\t\tv->posFrac -= 0x10000;\n"
            "\t\t\tif(v->isBgm)\n"
            "\t\t\t{\n"
            "\t\t\t\tif(v->ringCount == 0)\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\tv->ringRead++;\n"
            "\t\t\t\tif(v->ringRead >= v->ringFrames)\n"
            "\t\t\t\t\tv->ringRead = 0;\n"
            "\t\t\t\tv->ringCount--;\n"
            "\t\t\t}\n"
            "\t\t\telse\n"
            "\t\t\t\tv->pos++;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        new_pump_and_mix = (
            "static int Voice_IsStreamed(const Voice_t* v)\n"
            "{\n"
            "\treturn v->ring != NULL;\n"
            "}\n\n"
            "void Voice_Pump(OpenBGI_t* o, Voice_t* v)\n"
            "{\n"
            "\tuint32_t chunk = v->isBgm ? (v->rate / 4u) : (v->rate / 6u);\n"
            "\tuint32_t minLead = v->isBgm ? (v->rate / 2u) : (v->rate / 4u);\n"
            "\tuint32_t budget;\n"
            "\tif(!v->ring || v->done)\n"
            "\t\treturn;\n"
            "\tif(chunk < 1024u)\n"
            "\t\tchunk = 1024u;\n"
            "\tbudget = (v->ringCount < minLead) ? (minLead - v->ringCount + chunk) : chunk;\n"
            "\tif(budget > v->ringFrames - v->ringCount)\n"
            "\t\tbudget = v->ringFrames - v->ringCount;\n"
            "\tif(!v->isBgm && v->ringCount >= minLead && v->ringFrames - v->ringCount < chunk)\n"
            "\t\treturn;\n"
            "\tif(v->isBgm && v->ringFrames - v->ringCount <= v->rate / 2u)\n"
            "\t\treturn;\n"
            "\t{\n"
            "\t\tuint32_t got = 0;\n"
            "\t\twhile(got < budget && !v->done)\n"
            "\t\t{\n"
            "\t\t\tuint32_t w = v->ringRead + v->ringCount;\n"
            "\t\t\tuint32_t n = budget - got, space, r;\n"
            "\t\t\tif(w >= v->ringFrames)\n"
            "\t\t\t\tw -= v->ringFrames;\n"
            "\t\t\tspace = v->ringFrames - w;\n"
            "\t\t\tif(n > space)\n"
            "\t\t\t\tn = space;\n"
            "\t\t\tr = WmStream_Decode(v->stream, v->ring + (size_t)w * v->channels, n);\n"
            "\t\t\tv->ringCount += r;\n"
            "\t\t\tgot += r;\n"
            "\t\t\tif(r != n)\n"
            "\t\t\t{\n"
            "\t\t\t\tif(v->isBgm && WmStream_Continues(v->stream))\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tWmStream_Restart(o, v->stream);\n"
            "\t\t\t\t\tSND_DEBUG(o, \"music channel %d restarts (loop %d)\\n\", (int)(v - o->snd.bgmVoices), WmStream_LoopCount(o, v->stream) + 1);\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif(v->isBgm)\n"
            "\t\t\t\t\tSND_DEBUG(o, \"music channel %d reached its end\\n\", (int)(v - o->snd.bgmVoices));\n"
            "\t\t\t\tv->done = 1;\n"
            "\t\t\t\tbreak;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}\n\n"
            "static int Voice_Frame(const Voice_t* v, uint32_t index, int16_t* l, int16_t* r)\n"
            "{\n"
            "\tconst int16_t* p;\n"
            "\tif(Voice_IsStreamed(v))\n"
            "\t{\n"
            "\t\tuint32_t i;\n"
            "\t\tif(index >= v->ringCount)\n"
            "\t\t\treturn 0;\n"
            "\t\ti = v->ringRead + index;\n"
            "\t\tif(i >= v->ringFrames)\n"
            "\t\t\ti -= v->ringFrames;\n"
            "\t\tp = v->ring + (size_t)i * v->channels;\n"
            "\t}\n"
            "\telse\n"
            "\t{\n"
            "\t\tif(index >= v->frames)\n"
            "\t\t\treturn 0;\n"
            "\t\tp = v->samples + (size_t)index * v->channels;\n"
            "\t}\n"
            "\t*l = p[0];\n"
            "\t*r = v->channels == 2 ? p[1] : p[0];\n"
            "\treturn 1;\n"
            "}\n\n"
            "static void Voice_Mix(OpenBGI_t* o, Voice_t* v, int32_t* acc, int frames)\n"
            "{\n"
            "\tuint32_t step = (uint32_t)(((uint64_t)v->rate << 16) / WM_MIX_RATE);\n"
            "\tint i, streamed;\n"
            "\tif(!v->playing || !v->stream)\n"
            "\t\treturn;\n"
            "\tstreamed = Voice_IsStreamed(v);\n"
            "\tif(streamed)\n"
            "\t\tVoice_Pump(o, v);\n"
            "\tfor(i = 0; i < frames; i++)\n"
            "\t{\n"
            "\t\tint16_t l0, r0, l1, r1;\n"
            "\t\tint32_t l, r, frac = (int32_t)(v->posFrac >> 8);\n"
            "\t\tuint32_t idx = streamed ? 0u : v->pos;\n"
            "\t\tif(!Voice_Frame(v, idx, &l0, &r0))\n"
            "\t\t{\n"
            "\t\t\tif(!streamed)\n"
            "\t\t\t{\n"
            "\t\t\t\tv->playing = 0;\n"
            "\t\t\t\tv->pos = v->posFrac = 0;\n"
            "\t\t\t\tWmStream_Rewind(v->stream);\n"
            "\t\t\t}\n"
            "\t\t\telse if(v->done)\n"
            "\t\t\t{\n"
            "\t\t\t\tv->playing = 0;\n"
            "\t\t\t\tif(!v->isBgm)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tv->pos = v->posFrac = 0;\n"
            "\t\t\t\t\tv->ringRead = v->ringCount = 0;\n"
            "\t\t\t\t\tv->done = 0;\n"
            "\t\t\t\t\tWmStream_Rewind(v->stream);\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\treturn;\n"
            "\t\t}\n"
            "\t\tif(!Voice_Frame(v, idx + 1, &l1, &r1))\n"
            "\t\t\tl1 = l0, r1 = r0;\n"
            "\t\tl = l0 + ((((int32_t)l1 - l0) * frac) >> 8);\n"
            "\t\tr = r0 + ((((int32_t)r1 - r0) * frac) >> 8);\n"
            "\t\tacc[i * 2] += (int32_t)(l * v->gainL);\n"
            "\t\tacc[i * 2 + 1] += (int32_t)(r * v->gainR);\n"
            "\t\tv->posFrac += step;\n"
            "\t\twhile(v->posFrac >= 0x10000)\n"
            "\t\t{\n"
            "\t\t\tv->posFrac -= 0x10000;\n"
            "\t\t\tif(streamed)\n"
            "\t\t\t{\n"
            "\t\t\t\tif(v->ringCount == 0)\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\tv->ringRead++;\n"
            "\t\t\t\tif(v->ringRead >= v->ringFrames)\n"
            "\t\t\t\t\tv->ringRead = 0;\n"
            "\t\t\t\tv->ringCount--;\n"
            "\t\t\t\tif(!v->isBgm)\n"
            "\t\t\t\t\tv->pos++;\n"
            "\t\t\t}\n"
            "\t\t\telse\n"
            "\t\t\t\tv->pos++;\n"
            "\t\t}\n"
            "\t}\n"
            "}"
        )
        if old_pump_and_mix not in vc_s:
            raise RuntimeError("Voice_Pump / Voice_Mix block not found in voice.c")
        vc_s = vc_s.replace(old_pump_and_mix, new_pump_and_mix, 1)
        vc_p.write_text(vc_s, encoding="utf-8")

    # 4. src/snd/bw/source.c: read whole archive index in 1 Fs_FileRead in WmSource_OpenArc
    src_p = root / "src/snd/bw/source.c"
    src_s = src_p.read_text(encoding="utf-8")
    if "/* Bulk index read */" not in src_s:
        old_loop = (
            "\tfor(i = 0; i < count && !found; i++)\n"
            "\t{\n"
            "\t\tuint8_t e[0x80];\n"
            "\t\tchar nm[0x60];\n"
            "\t\tuint32_t k;\n"
            "\t\tif(Fs_FileRead(f, e, recSize) != recSize)\n"
            "\t\t\tbreak;\n"
            "\t\tmemcpy(nm, e, nameSize);\n"
            "\t\tnm[nameSize - 1] = 0;\n"
            "\t\tfor(k = 0; nm[k]; k++)\n"
            "\t\t\tif(nm[k] >= 'A' && nm[k] <= 'Z')\n"
            "\t\t\t\tnm[k] = (char)(nm[k] + 32);\n"
            "\t\tif(strcmp(nm, want) == 0)\n"
            "\t\t{\n"
            "\t\t\tmemcpy(&off, e + nameSize, 4);\n"
            "\t\t\tmemcpy(&size, e + nameSize + 4, 4);\n"
            "\t\t\tfound = 1;\n"
            "\t\t}\n"
            "\t}"
        )
        new_loop = (
            "\t/* Bulk index read */\n"
            "\tif(count > 0 && count <= 0x100000u)\n"
            "\t{\n"
            "\t\tuint32_t idxBytes = count * recSize;\n"
            "\t\tuint8_t* raw = (uint8_t*)BGI_Alloc(idxBytes);\n"
            "\t\tif(Fs_FileRead(f, raw, idxBytes) == idxBytes)\n"
            "\t\t{\n"
            "\t\t\tfor(i = 0; i < count && !found; i++)\n"
            "\t\t\t{\n"
            "\t\t\t\tconst uint8_t* e = raw + (size_t)i * recSize;\n"
            "\t\t\t\tchar nm[0x60];\n"
            "\t\t\t\tuint32_t k;\n"
            "\t\t\t\tmemcpy(nm, e, nameSize);\n"
            "\t\t\t\tnm[nameSize - 1] = 0;\n"
            "\t\t\t\tfor(k = 0; nm[k]; k++)\n"
            "\t\t\t\t\tif(nm[k] >= 'A' && nm[k] <= 'Z')\n"
            "\t\t\t\t\t\tnm[k] = (char)(nm[k] + 32);\n"
            "\t\t\t\tif(strcmp(nm, want) == 0)\n"
            "\t\t\t\t{\n"
            "\t\t\t\t\tmemcpy(&off, e + nameSize, 4);\n"
            "\t\t\t\t\tmemcpy(&size, e + nameSize + 4, 4);\n"
            "\t\t\t\t\tfound = 1;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tBGI_Free(raw);\n"
            "\t}"
        )
        if old_loop not in src_s:
            raise RuntimeError("WmSource_OpenArc index loop not found in source.c")
        src_p.write_text(src_s.replace(old_loop, new_loop, 1), encoding="utf-8")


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
            "\t\tFile_Close(&s->dataFile);\n"
            "\t\ts->dataFile = f;\n"
            "\t\tf.h = NULL;\n"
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
            "\tArcEntry_t* e = FileSet_FindEntry(o, s, name);\n"
            "\tif(!e)\n"
            "\t\treturn ARC_ERR_NOT_FOUND;\n"
            "\tif(!s->dataFile.h && !File_OpenRead(o, &s->dataFile, s->name))\n"
            "\t\treturn ARC_ERR_OPEN;\n"
            "\tif(size == 0)\n"
            "\t\tsize = e->size;\n"
            "\tif(size > e->size)\n"
            "\t\treturn ARC_ERR_OFFSET;\n"
            "\tif(off + size > e->size)\n"
            "\t\treturn ARC_ERR_RANGE;\n"
            "\tif(!dst)\n"
            "\t\treturn size;\n"
            "\tFile_Seek(&s->dataFile, s->dataBase + e->offset + off);\n"
            "\treturn File_Read(&s->dataFile, dst, size);\n"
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
            "#include \"bgi/core.h\"\n\n"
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
            "\tWorkerPool_SetCallback(c->pool, Compositor_Worker, c);\n"
            "\tWorkerPool_Run(o, c->pool, parallel && c->jobCount > 1);\n"
            "\tWorkerPool_SetCallback(c->pool, NULL, NULL);\n"
            "}"
        )
        if old_rj not in cpcs:
            raise RuntimeError("Compositor_RunJobs not found in compositor.c")
        cpcs = cpcs.replace(old_rj, new_rj, 1)
        cpc.write_text(cpcs, encoding="utf-8")

    # 5. src/gfx/map.c: guard lazy Map_Refresh under WorkerPool_Lock
    mp = root / "src/gfx/map.c"
    mps = mp.read_text(encoding="utf-8")
    if "WorkerPool_Lock(o->gfx.workerPool)" not in mps:
        old_md = "\tif(m->dirty)\n\t\tMap_Refresh(o, m);"
        new_md = (
            "\t{\n"
            "\t\tint locked = WorkerPool_Lock(o->gfx.workerPool);\n"
            "\t\tif(m->dirty)\n"
            "\t\t\tMap_Refresh(o, m);\n"
            "\t\tWorkerPool_Unlock(o->gfx.workerPool, locked);\n"
            "\t}"
        )
        if old_md not in mps:
            raise RuntimeError("Map_Draw dirty check not found in map.c")
        mp.write_text(mps.replace(old_md, new_md, 1), encoding="utf-8")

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
        "%/gfx/font.o %/gfx/compositor.o %/gfx/text/layout_common.o %/vm/ops_gfx2.o "
        "%/base/cbg.o %/base/cbg2.o %/core/dsc.o %/sys/screen.o "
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
    print(f"Patched OpenBGI 1.644 + Switch P0-P2 performance optimizations in {root}")


if __name__ == "__main__":
    main()
