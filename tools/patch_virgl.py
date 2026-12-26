#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""patch_virgl.py SRC - vslop's fixes to virglrenderer's source tree SRC.

Applied by tools/build_virgl_linux.sh and tools/build_mingw_virgl.sh after
tools/fetch_pinned.sh has unpacked the pinned version. Each patch checks
that its anchor text is there exactly once and fails the build otherwise,
so a new virglrenderer version cannot skip one silently.

1. UCMP as an integer select (vrend_shader.c). TGSI's UCMP is the guest's
   select ("c ? a : b"), for floats and integers alike. vrend typed its
   sources as floats, so an integer constant became
   uintBitsToFloat(uvec4(4U)): a denormal float. GLSL lets a compiler flush
   denormals to zero, and some do at compile time (the Intel UHD 620's
   Windows driver; Mesa's virgl): the select then yields 0. Firefox's text
   shader (WebRender, packed subpixel glyphs) picks its slot count with such
   a select, divides by it and draws no text. Now a UCMP with no float
   source modifiers takes its sources as unsigned integers (integer
   constants stay uvec4) and selects bits with & and |, exact on every
   driver; one with modifiers keeps the float form.
"""
import sys

UCMP_HELPER_ANCHOR = """// TODO Consider exposing non-const ctx-> members as args to make *ctx const
static bool
get_source_info(struct dump_ctx *ctx,"""

UCMP_HELPER = """/* vslop patch 1 (tools/patch_virgl.py): a UCMP whose sources carry no float
 * modifiers is translated as an integer select. With float-typed sources an
 * integer constant became uintBitsToFloat(uvec4(4U)), a denormal float that
 * host compilers may flush to zero. */
static bool
vslop_ucmp_int_select(const struct tgsi_full_instruction *inst)
{
   if (inst->Instruction.Opcode != TGSI_OPCODE_UCMP)
      return false;
   for (unsigned i = 0; i < inst->Instruction.NumSrcRegs && i < TGSI_FULL_MAX_SRC_REGISTERS; i++)
      if (inst->Src[i].Register.Negate || inst->Src[i].Register.Absolute)
         return false;
   return true;
}

"""

UCMP_STYPE_ANCHOR = """   enum tgsi_opcode_type stype = tgsi_opcode_infer_src_type(inst->Instruction.Opcode);

   if (stype == TGSI_TYPE_SIGNED || stype == TGSI_TYPE_UNSIGNED)"""

UCMP_STYPE = """   enum tgsi_opcode_type stype = tgsi_opcode_infer_src_type(inst->Instruction.Opcode);

   if (vslop_ucmp_int_select(inst))
      stype = TGSI_TYPE_UNSIGNED;   /* vslop patch 1 */

   if (stype == TGSI_TYPE_SIGNED || stype == TGSI_TYPE_UNSIGNED)"""

UCMP_EMIT_ANCHOR = """   case TGSI_OPCODE_UCMP:
      emit_buff(&ctx->glsl_strbufs, "%s = mix(%s, %s, notEqual(floatBitsToUint(%s), uvec4(0.0)))%s;\\n", dsts[0], srcs[2], srcs[1], srcs[0], writemask);
      break;"""

UCMP_EMIT = """   case TGSI_OPCODE_UCMP:
      if (vslop_ucmp_int_select(inst))   /* vslop patch 1: the sources are uvec4 */
         emit_buff(&ctx->glsl_strbufs, "%s = uintBitsToFloat((%s & (uvec4(0U) - uvec4(notEqual(%s, uvec4(0U))))) | (%s & ~(uvec4(0U) - uvec4(notEqual(%s, uvec4(0U))))))%s;\\n",
                   dsts[0], srcs[1], srcs[0], srcs[2], srcs[0], writemask);
      else
         emit_buff(&ctx->glsl_strbufs, "%s = mix(%s, %s, notEqual(floatBitsToUint(%s), uvec4(0.0)))%s;\\n", dsts[0], srcs[2], srcs[1], srcs[0], writemask);
      break;"""


def replace_once(text, old, new, what):
    n = text.count(old)
    if n != 1:
        sys.exit("patch_virgl: %s: anchor found %d times (want 1)" % (what, n))
    return text.replace(old, new)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_virgl.py SRC")
    path = sys.argv[1].rstrip("/") + "/src/vrend/vrend_shader.c"
    with open(path, encoding="utf-8") as f:
        s = f.read()
    if "vslop_ucmp_int_select" in s:
        sys.exit("patch_virgl: %s is patched already" % path)
    s = replace_once(s, UCMP_HELPER_ANCHOR, UCMP_HELPER + UCMP_HELPER_ANCHOR, "patch 1 (helper)")
    s = replace_once(s, UCMP_STYPE_ANCHOR, UCMP_STYPE, "patch 1 (source type)")
    s = replace_once(s, UCMP_EMIT_ANCHOR, UCMP_EMIT, "patch 1 (emit)")
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    print("patch_virgl: patch 1 (UCMP as an integer select) applied")


main()
