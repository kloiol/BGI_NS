#!/usr/bin/env python3
"""Patch upstream Cytlan/openbgi to add generic Ethornell/BGI 1.644 support."""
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
        # Find enum block containing OPFAM_91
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

    # First pass: collect all hex values per family block inside kOpSet so we can
    # verify OPFAM_91 by fingerprint (op 0x00 and 0x09 introduced at GEN_1_653: bit17=0, bit18=1).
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
        old = "	else if(gen < GEN_1_653)\n		count = 5;"
        new = (
            "	else if(gen < GEN_1_644)\n"
            "		count = 5;\n"
            "	else if(gen < GEN_1_653)\n"
            "		count = 7;"
        )
        if old not in s:
            raise RuntimeError("Text_SetFunction count check not found in text.c")
        s = s.replace(old, new, 1)
    # Do not fatally reject valid 0x80000000.. text function IDs when a fan-patched
    # boot script causes opcode detection to pick an older profile (e.g. 1.599 vs 1.616).
    old_rej = "	if(idx >= count)\n		return 0x80000007;"
    new_rej = "	if(idx >= count && gen < GEN_1_529)\n		return 0x80000007;"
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

    # Also lower any other op91_add entries still gated at GEN_1_653 to GEN_1_644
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
    # 1. src/fs/arc.c: allow '/' as well as '\\' in Path_DirName / Path_BaseName
    #    so FileSetList ("80 38", e.g. data01xxx.arc) matches POSIX baseDir paths.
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

    # 2. src/fs/paths.c: recognize trailing '/' in SetBaseDir and '/' in SetBootProgram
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

    # 3. src/fs/loadfile.c: recognize '/' in FindFiles subdirectory recursion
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




    # 3. src/fs/paths.c: DriveReady must treat POSIX absolute paths ('/...') as ready
    #    (otherwise Dir_Exists, ReadFileRange, SaveLoad, and GlobalDB_Load all fail on Android/Linux!),
    #    and PathPrefix / Program_Is must recognize '/' as a path separator.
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

    # 4. src/fs/file.c, src/fs/loadfile.c, src/vm/ops_sys.c: recognize leading '/' as absolute path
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
    # 1. src/core/ftfont.c: when a Latin monospace font lacks U+3042, derive fullAdv from 2 * advance('M')
    #    so DroidSansMono / RobotoMono (0.6em) scales cleanly to OpenBGI's 0.5em half-width cell.
    ft_p = root / "src/core/ftfont.c"
    ft_s = ft_p.read_text(encoding="utf-8")
    old_ft = (
        "	if(gi && FT_Load_Glyph(ft, gi, FT_LOAD_NO_SCALE) == 0)\n"
        "		fullAdv = ft->glyph->advance.x;\n"
        "	if(fullAdv <= 0)\n"
        "		fullAdv = ft->units_per_EM;"
    )
    new_ft = (
        "	if(gi && FT_Load_Glyph(ft, gi, FT_LOAD_NO_SCALE) == 0)\n"
        "		fullAdv = ft->glyph->advance.x;\n"
        "	if(fullAdv <= 0)\n"
        "	{\n"
        "		FT_UInt mgi = FT_Get_Char_Index(ft, 0x004d);\n"
        "		if(mgi && FT_Load_Glyph(ft, mgi, FT_LOAD_NO_SCALE) == 0 && ft->glyph->advance.x > 0)\n"
        "			fullAdv = ft->glyph->advance.x * 2;\n"
        "	}\n"
        "	if(fullAdv <= 0)\n"
        "		fullAdv = ft->units_per_EM;"
    )
    if "FT_Get_Char_Index(ft, 0x004d)" not in ft_s:
        if old_ft not in ft_s:
            raise RuntimeError("fullAdv block not found in ftfont.c")
        ft_s = ft_s.replace(old_ft, new_ft, 1)
        ft_p.write_text(ft_s, encoding="utf-8")

    # 1b. src/core/ftfont.c: for custom single-byte translation fonts that map
    #     Shift-JIS 0xA1..0xDF bytes to Latin-1 U+00A1..U+00DF instead of
    #     halfwidth katakana U+FF61..U+FF9F, fall back to U+00A1..U+00DF when
    #     the primary face has no glyph at U+FF61..U+FF9F.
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

    # 1c. src/core/ftfont.c: match Windows GDI for unmapped characters by rendering
    #     the font's own .notdef (glyph 0) when it has a non-empty outline, falling
    #     back to U+25A1 ("□") only when .notdef is blank.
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

    # 2. src/gfx/text/layout_h.c: prevent right-edge clipping of wide Latin glyphs ('m', 'w')
    #    if a fallback proportional font is used with proportional == 0.
    lh_p = root / "src/gfx/text/layout_h.c"
    lh_s = lh_p.read_text(encoding="utf-8")
    old_lh = (
        "		else\n"
        "		{\n"
        "			width = dbcs ? cw : cw / 2;\n"
        "			gap = 0;\n"
        "		}"
    )
    new_lh = (
        "		else\n"
        "		{\n"
        "			width = dbcs ? cw : cw / 2;\n"
        "			if(!dbcs && g.right + 1 > width && g.right + 1 <= cw)\n"
        "				width = g.right + 1;\n"
        "			gap = 0;\n"
        "		}"
    )
    if "g.right + 1 > width" not in lh_s:
        if old_lh not in lh_s:
            raise RuntimeError("non-proportional width block not found in layout_h.c")
        lh_s = lh_s.replace(old_lh, new_lh, 1)
        lh_p.write_text(lh_s, encoding="utf-8")

    # 3. src/sys/inputmap.c: default tapDelay to 50 ms so Steps_Click separates
    #    Move -> Down -> Up across Yield/WaitTimerKey loops in menus like Save/Load.
    im_p = root / "src/sys/inputmap.c"
    im_s = im_p.read_text(encoding="utf-8")
    old_im = "	o->input.steps.tapDelay = 0;"
    new_im = "	o->input.steps.tapDelay = 50;"
    if new_im not in im_s:
        if old_im not in im_s:
            raise RuntimeError("tapDelay = 0 not found in inputmap.c")
        im_s = im_s.replace(old_im, new_im, 1)
        im_p.write_text(im_s, encoding="utf-8")



def patch_ops_gfx2_c(root: Path) -> None:
    p = root / "src/vm/ops_gfx2.c"
    s = p.read_text(encoding="utf-8")
    if "Opcode_Gfx2_AlphaDilate" in s:
        return

    handler = (
        "/* 92 1B (1.640 on): dst, src, radius ->\n"
        " * Dilate src (PM_ARGB32) alpha by box radius (1..3) into a new PM_GRAY8\n"
        " * bitmap (src.w + 16) x (src.h + 16) centered at (8, 8), then erase the\n"
        " * interior using src alpha (outline / glow mask). */\n"
        "static int Opcode_Gfx2_AlphaDilate(OpenBGI_t* o, Thread_t* t)\n"
        "{\n"
        "\tint radius = (int)Thread_Pop(t);\n"
        "\tint srcNo = (int)Thread_Pop(t);\n"
        "\tint dstNo = (int)Thread_Pop(t);\n"
        "\tBmp_t src, dst;\n"
        "\tuint8_t* alphaCopy = NULL;\n"
        "\tint x, y, dx, dy;\n"
        "\tif(radius < 1 || radius > 3)\n"
        "\t\treturn 0;\n"
        "\tif(!BmpMgr_GetInfo(o->gfx.bmpMgr, &src, srcNo) || src.mode != PM_ARGB32 || !src.pixels || src.w <= 0 || src.h <= 0)\n"
        "\t\treturn 0;\n"
        "\tif(dstNo == srcNo)\n"
        "\t{\n"
        "\t\talphaCopy = (uint8_t*)BGI_Alloc((size_t)src.w * (size_t)src.h);\n"
        "\t\tif(!alphaCopy)\n"
        "\t\t\treturn 0;\n"
        "\t\tfor(y = 0; y < src.h; y++)\n"
        "\t\t{\n"
        "\t\t\tconst uint8_t* srow = src.pixels + (size_t)y * (size_t)src.pitch;\n"
        "\t\t\tuint8_t* arow = alphaCopy + (size_t)y * (size_t)src.w;\n"
        "\t\t\tfor(x = 0; x < src.w; x++)\n"
        "\t\t\t\tarow[x] = srow[x * 4 + 3];\n"
        "\t\t}\n"
        "\t}\n"
        "\tif(!BmpMgr_Create(o->gfx.bmpMgr, dstNo, src.w + 16, src.h + 16, PM_GRAY8) ||\n"
        "\t   !BmpMgr_GetInfo(o->gfx.bmpMgr, &dst, dstNo) || !dst.pixels)\n"
        "\t{\n"
        "\t\tBGI_Free(alphaCopy);\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tfor(y = 0; y < src.h; y++)\n"
        "\t{\n"
        "\t\tconst uint8_t* srow = alphaCopy ? (alphaCopy + (size_t)y * (size_t)src.w)\n"
        "\t\t                                : (src.pixels + (size_t)y * (size_t)src.pitch);\n"
        "\t\tfor(x = 0; x < src.w; x++)\n"
        "\t\t{\n"
        "\t\t\tuint8_t a = alphaCopy ? srow[x] : srow[x * 4 + 3];\n"
        "\t\t\tif(!a)\n"
        "\t\t\t\tcontinue;\n"
        "\t\t\tfor(dy = -radius; dy <= radius; dy++)\n"
        "\t\t\t{\n"
        "\t\t\t\tuint8_t* drow = dst.pixels + (size_t)(y + 8 + dy) * (size_t)dst.pitch;\n"
        "\t\t\t\tfor(dx = -radius; dx <= radius; dx++)\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\tint px = x + 8 + dx;\n"
        "\t\t\t\t\tint sum = (int)drow[px] + (int)a;\n"
        "\t\t\t\t\tdrow[px] = (uint8_t)(sum > 255 ? 255 : sum);\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\tfor(y = 0; y < src.h; y++)\n"
        "\t{\n"
        "\t\tconst uint8_t* srow = alphaCopy ? (alphaCopy + (size_t)y * (size_t)src.w)\n"
        "\t\t                                : (src.pixels + (size_t)y * (size_t)src.pitch);\n"
        "\t\tuint8_t* drow = dst.pixels + (size_t)(y + 8) * (size_t)dst.pitch + 8;\n"
        "\t\tfor(x = 0; x < src.w; x++)\n"
        "\t\t{\n"
        "\t\t\tint a = alphaCopy ? srow[x] : srow[x * 4 + 3];\n"
        "\t\t\tif(a)\n"
        "\t\t\t\tdrow[x] = (uint8_t)((drow[x] * (0x100 - a)) >> 8);\n"
        "\t\t}\n"
        "\t}\n"
        "\tBGI_Free(alphaCopy);\n"
        "\treturn 0;\n"
        "}\n\n"
        "static int Opcode_Gfx2_Text("
    )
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


def patch_engine_detect(root: Path) -> None:
    """When a loose patched boot program (e.g. fan translation ipl._bp) overrides
    system.arc and leaves Detect_Game with an ambiguous opcode range, consult the
    original boot program in the boot archive to narrow the engine profile and
    product name without altering runtime script execution."""
    p = root / "src/sys/engine.c"
    s = p.read_text(encoding="utf-8")
    if "loose %s narrowed by %s" in s:
        return
    old = (
        "	else if(Detect_Game(o, &set, isForced || o->engine.optPreview ? NULL : stderr, \"openbgi: \", &r) != DETECT_NONE && !isForced)\n"
        "	{\n"
        "		if(Engine_SelectProfile(o, r.profile))"
    )
    new = (
        "	else if(Detect_Game(o, &set, isForced || o->engine.optPreview ? NULL : stderr, \"openbgi: \", &r) != DETECT_NONE && !isForced)\n"
        "	{\n"
        "		if(r.how == DETECT_OPCODES && strcmp(arc, \".\") != 0 && Dir_Exists(o, o->files.baseDir, file))\n"
        "		{\n"
        "			char arcPath[0x208];\n"
        "			uint8_t* abuf = (uint8_t*)BGI_Alloc(LoadFile_BufferSize(o));\n"
        "			uint32_t an;\n"
        "			PathJoin(arcPath, o->files.baseDir, arc);\n"
        "			an = Arc_Read(o, abuf, arcPath, file);\n"
        "			if(an < 0x80000000u && an > 0)\n"
        "			{\n"
        "				DetectSet_t aset;\n"
        "				DetectResult_t ar;\n"
        "				DetectSet_Init(&aset);\n"
        "				DetectSet_Add(o, &aset, file, abuf, an, 1);\n"
        "				Engine_AddSysprg(o, &aset);\n"
        "				if(Detect_Game(o, &aset, NULL, \"\", &ar) != DETECT_NONE &&\n"
        "					(ar.how != DETECT_OPCODES || ar.gen > r.gen) &&\n"
        "					(r.fitLast == GEN_COUNT || ar.gen <= r.fitLast))\n"
        "				{\n"
        "					if(!o->engine.optPreview)\n"
        "						fprintf(stderr, \"openbgi: loose %s narrowed by %s -> profile %s\\n\", file, arc, ar.profile);\n"
        "					strcpy(r.profile, ar.profile);\n"
        "					r.gen = ar.gen;\n"
        "					if(!r.product[0] && ar.product[0])\n"
        "						strcpy(r.product, ar.product);\n"
        "					if(r.entry < 0 && ar.entry >= 0)\n"
        "						r.entry = ar.entry;\n"
        "				}\n"
        "				DetectSet_Free(&aset);\n"
        "			}\n"
        "			BGI_Free(abuf);\n"
        "		}\n"
        "		if(Engine_SelectProfile(o, r.profile))"
    )
    if old not in s:
        raise RuntimeError("Detect_Game block not found in engine.c")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")



def patch_ops_sys_c(root: Path) -> None:
    """Treat GFree(0) (opcode 80 21 with NULL pointer) as a safe no-op returning 0
    instead of raising MSG_GFREE_BAD_ADDRESS, matching real Ethornell behavior for
    scripts (such as save-menu userdata cleanup) that free an unallocated pointer."""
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
    patch_posix_paths(root)
    patch_font_and_touch(root)
    patch_engine_detect(root)
    patch_ops_sys_c(root)
    print(f"Patched OpenBGI 1.644 support in {root}")


if __name__ == "__main__":
    main()
