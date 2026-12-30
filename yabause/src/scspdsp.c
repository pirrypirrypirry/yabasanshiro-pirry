/*  Copyright 2015 Theo Berkau

    This file is part of Yabause.

    Yabause is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    Yabause is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Yabause; if not, write to the Free Software
    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301  USA
*/
/*
        Copyright 2019 devMiyax(smiyaxdev@gmail.com)

This file is part of YabaSanshiro.

        YabaSanshiro is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

YabaSanshiro is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

        You should have received a copy of the GNU General Public License
along with YabaSanshiro; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301  USA
*/

#include "scsp.h"
#include "scspdsp.h"


//saturate 24 bit signed integer
static INLINE s32 saturate_24(s32 value)
{
   if (value > 8388607)
      value = 8388607;

   if (value < (-8388608))
      value = (-8388608);

   return value;
}


#define sign_x_to_s32(_bits, _value) (((int)((u32)(_value) << (32 - _bits))) >> (32 - _bits))
#define min(a,b) (a<b)?a:b

static INLINE unsigned clz(u32 v)
{
#if defined(__GNUC__) || defined(__clang__) || defined(__ICC) || defined(__INTEL_COMPILER)
  return __builtin_clz(v);
#elif defined(_MSC_VER)
  unsigned long idx;

  _BitScanReverse(&idx, v);

  return 31 ^ idx;
#else
  unsigned ret = 0;
  unsigned tmp;

  tmp = !(v & 0xFFFF0000) << 4; v <<= tmp; ret += tmp;
  tmp = !(v & 0xFF000000) << 3; v <<= tmp; ret += tmp;
  tmp = !(v & 0xF0000000) << 2; v <<= tmp; ret += tmp;
  tmp = !(v & 0xC0000000) << 1; v <<= tmp; ret += tmp;
  tmp = !(v & 0x80000000) << 0;            ret += tmp;

  return(ret);
#endif
}

//sign extended to 32 bits instead of 24
static s32 INLINE float_to_int(u16 f_val)
{
   u32 sign = (f_val >> 15) & 1;
   u32 sign_inverse = (!sign) & 1;
   u32 exponent = (f_val >> 11) & 0xf;
   u32 mantissa = f_val & 0x7FF;

   s32 ret_val = sign << 31;

   if (exponent > 11)
   {
      exponent = 11;
      ret_val |= (sign << 30);
   }
   else
      ret_val |= (sign_inverse << 30);

   ret_val |= mantissa << 19;

   ret_val = ret_val >> (exponent + (1 << 3));

   return ret_val;
}

static u16 INLINE int_to_float(u32 i_val)
{
   u32 sign = (i_val >> 23) & 1;
   u32 exponent = 0;

   if (sign != 0)
      i_val = (~i_val) & 0x7FFFFF;

   if (i_val <= 0x1FFFF)
   {
      i_val *= 64;
      exponent += 0x3000;
   }

   if (i_val <= 0xFFFFF)
   {
      i_val *= 8;
      exponent += 0x1800;
   }

   if (i_val <= 0x3FFFFF)
   {
      i_val *= 2;
      exponent += 0x800;
   }

   if (i_val <= 0x3FFFFF)
   {
      i_val *= 2;
      exponent += 0x800;
   }

   if (i_val <= 0x3FFFFF)
      exponent += 0x800;

   i_val >>= 11;
   i_val &= 0x7ff;
   i_val |= exponent;

   if (sign != 0)
      i_val ^= (0x7ff | (1 << 15));

   return i_val;
}


/* One DSP step, inline; ring_mask = (0x2000 << rbl) - 1, rbp12 = rbp << 12 (constant per sample).
   Bit-exact with the former ScspDspExec. */
/* The eleven values read and written by every step, kept local per sample (registers) instead of global. */
struct dsp_reg {
  s32 inputs; s32 y_reg; u16 frc_reg; u16 adrs_reg; u32 shift_reg; s64 product;
  u32 read_value; u32 write_value; int read_pending; int write_pending; u32 io_addr;
};
static inline __attribute__((always_inline)) void dsp_reg_load(struct dsp_reg* r, const ScspDsp* dsp)
{
  r->inputs = dsp->inputs; r->y_reg = dsp->y_reg; r->frc_reg = dsp->frc_reg; r->adrs_reg = dsp->adrs_reg;
  r->shift_reg = dsp->shift_reg; r->product = dsp->product; r->read_value = dsp->read_value;
  r->write_value = dsp->write_value; r->read_pending = dsp->read_pending; r->write_pending = dsp->write_pending;
  r->io_addr = dsp->io_addr;
}
static inline __attribute__((always_inline)) void dsp_reg_sichern(ScspDsp* dsp, const struct dsp_reg* r)
{
  dsp->inputs = r->inputs; dsp->y_reg = r->y_reg; dsp->frc_reg = r->frc_reg; dsp->adrs_reg = r->adrs_reg;
  dsp->shift_reg = r->shift_reg; dsp->product = r->product; dsp->read_value = r->read_value;
  dsp->write_value = r->write_value; dsp->read_pending = r->read_pending; dsp->write_pending = r->write_pending;
  dsp->io_addr = r->io_addr;
}

static inline __attribute__((always_inline)) void dsp_step(ScspDsp* dsp, struct dsp_reg* r, u64 instr, u16* sound_ram_16,
                                                              u32 mdec_ct, u32 ring_mask, u32 rbp12)
{
  union ScspDspInstruction inst;
  s32 ShifterOutput;
  u32 SGAOutput;
  u16 y_in;

  inst.all = instr;

  const unsigned TEMPWriteAddr = (inst.part.twa + mdec_ct) & 0x7F;
  const unsigned TEMPReadAddr = (inst.part.tra + mdec_ct) & 0x7F;
  const unsigned ira = inst.part.ira;
  const unsigned sh0 = inst.part.shift0, sh1 = inst.part.shift1;

  if (ira & 0x20) {
    if (ira & 0x10) {
      if (!(ira & 0xE))
        r->inputs = dsp->exts[ira & 0x1] << 8;
    }else{
      r->inputs = dsp->mixs[ira & 0xF] << 4;
    }
  }else{
    r->inputs = dsp->mems[ira & 0x1F];
  }

  const int INPUTS = sign_x_to_s32(24, r->inputs);
  const int TEMP = sign_x_to_s32(24, dsp->temp[TEMPReadAddr]);
  const int X = inst.part.xsel ? INPUTS : TEMP;

  /* Y and SGA read y_reg/shift_reg before they are updated further below */
  switch (inst.part.ysel) {
    case 0:  y_in = r->frc_reg; break;
    case 1:  y_in = dsp->coef[inst.part.coef]; break;
    case 2:  y_in = (u16)((r->y_reg >> 11) & 0x1FFF); break;
    default: y_in = (u16)((r->y_reg >> 4) & 0x0FFF); break;
  }
  SGAOutput = inst.part.bsel ? r->shift_reg : (u32)TEMP;

  if (inst.part.yrl) {
    r->y_reg = INPUTS & 0xFFFFFF;
  }

  ShifterOutput = (u32)sign_x_to_s32(26, r->shift_reg) << (sh0 ^ sh1);

  if (!sh1)
  {
    if(ShifterOutput > 0x7FFFFF)
      ShifterOutput = 0x7FFFFF;
    else if(ShifterOutput < -0x800000)
      ShifterOutput = 0x800000;
  }
  ShifterOutput &= 0xFFFFFF;

  if (inst.part.ewt)
    dsp->efreg[inst.part.ewa] = (ShifterOutput >> 8);

  if (inst.part.twt)
    dsp->temp[TEMPWriteAddr] = ShifterOutput;

  if (inst.part.frcl)
    r->frc_reg = (sh0 & sh1) ? (unsigned)(ShifterOutput & 0xFFF) : (unsigned)(ShifterOutput >> 11);

  r->product = ((s64)sign_x_to_s32(13, y_in) * X) >> 12;

  if (inst.part.negb)
    SGAOutput = -SGAOutput;

  if (inst.part.zero)
    SGAOutput = 0;

  r->shift_reg = (r->product + SGAOutput) & 0x3FFFFFF;

  if (inst.part.iwt)
  {
    dsp->mems[inst.part.iwa] = r->read_value;
  }

  if (r->read_pending)
  {
    u16 tmp = sound_ram_16[r->io_addr];
    r->read_value = (r->read_pending == 2) ? (tmp << 8) : float_to_int(tmp);
    r->read_pending = 0;
  }
  else if (r->write_pending)
  {
    if (!(r->io_addr & 0x40000)) {
      sound_ram_16[r->io_addr] = r->write_value;
    }
    r->write_pending = 0;
  }
  {
    u16 addr;

    addr = dsp->madrs[inst.part.masa];
    addr += inst.part.nxadr;

    if (inst.part.adreb)
    {
      addr += sign_x_to_s32(12, r->adrs_reg);
    }

    if (!inst.part.table)
    {
      addr += mdec_ct;
      addr &= ring_mask;
    }

    r->io_addr = (addr + rbp12) & 0x3FFFF;

    if (inst.part.mrd)
    {
      r->read_pending = 1 + inst.part.nofl;
    }
    if (inst.part.mwt)
    {
      r->write_pending = 1;
      r->write_value = inst.part.nofl ? (ShifterOutput >> 8) : int_to_float(ShifterOutput);
    }
    if (inst.part.adrl)
    {
      r->adrs_reg = (sh0 & sh1) ? (u16)(ShifterOutput >> 12) : (u16)((INPUTS >> 16) & 0xFFF);
    }
  }
}

void ScspDspExec(ScspDsp* dsp, int addr, u8 * sound_ram)
{
  struct dsp_reg r;
  dsp_reg_load(&r, dsp);
  dsp_step(dsp, &r, dsp->mpro[addr], (u16*)sound_ram, dsp->mdec_ct, (0x2000 << dsp->rbl) - 1, (u32)dsp->rbp << 12);
  dsp_reg_sichern(dsp, &r);
}

/* Runs of empty instructions (consecutive mpro==0): only the first two have an effect (each step completes at most one
   pending read/write); from the third on nothing is pending and the state repeats, so they are skipped.
   The step list is rebuilt whenever the program changes (g_dsp_prog_gen: both mpro write paths, load, reset). */
volatile u32 g_dsp_prog_gen = 1;
static u32 s_np_gen = 0;
static int s_np_n = -1, s_np_cnt = 0;
static u8 s_np_idx[128];

/* Decoded form of the DSP program. Everything that is constant per program (operand addresses, shift amounts, which
   memory access completes in which step) is resolved once when the program changes instead of once per step and sample.
   The first and the last step of a sample still run through dsp_step(), so the state kept between samples is the same. */
enum {
  DO_XSEL = 1, DO_BSEL = 2, DO_NEGB = 4, DO_ZERO = 8,
  DO_HOLD = 0x10,      /* input address without a source: keeps the previous input */
  DO_YRL = 0x20,
  DO_SHIFT = 0x40,     /* the shifter output is used by this step */
  DO_SAT = 0x80, DO_EWT = 0x100, DO_TWT = 0x200, DO_FRCL = 0x400, DO_SH3 = 0x800,
  DO_IWT = 0x1000,
  DO_RD = 0x2000,      /* the read started by the previous step completes here */
  DO_RDNF = 0x4000,    /* ... without float conversion */
  DO_WR = 0x8000,      /* the write started by the previous step completes here */
  DO_ADDR = 0x10000,   /* starts a memory access */
  DO_MWT = 0x20000, DO_NOFL = 0x40000, DO_ADREB = 0x80000, DO_TABLE = 0x100000, DO_ADRL = 0x200000,
  DO_MEM = DO_IWT | DO_RD | DO_WR | DO_ADDR | DO_ADRL
};
struct dsp_op {
  const s32* in; const u16* y; u32 f;
  u8 ish, tra, twa, sh, ewa, iwa, masa, nxadr;
};
static struct dsp_op s_op[128];
static int s_op_ok = 0;
static const ScspDsp* s_op_dsp = NULL;
static s32 s_op_exts[2];
static u16 s_op_y[3];       /* Y sources that change while the program runs: FRC, Y_REG >> 11, Y_REG >> 4 */

static void dsp_decode(const ScspDsp* dsp, const u8* idx, int cnt)
{
  int k;
  s_op_dsp = dsp;
  s_op_ok = cnt >= 3;
  for (k = 0; k < cnt; k++) {
    union ScspDspInstruction i, p;
    struct dsp_op* o = &s_op[k];
    u32 f = 0;
    i.all = dsp->mpro[idx[k]];
    p.all = k ? dsp->mpro[idx[k - 1]] : 0;
    if (i.part.mrd && i.part.mwt) s_op_ok = 0;   /* the write would stay pending for another step */
    o->ish = 0;
    if (!(i.part.ira & 0x20)) o->in = &dsp->mems[i.part.ira & 0x1F];
    else if (!(i.part.ira & 0x10)) { o->in = &dsp->mixs[i.part.ira & 0xF]; o->ish = 4; }
    else if (!(i.part.ira & 0xE)) { o->in = &s_op_exts[i.part.ira & 1]; o->ish = 8; }
    else { o->in = &s_op_exts[0]; f |= DO_HOLD; }
    o->y = i.part.ysel == 1 ? &dsp->coef[i.part.coef] : &s_op_y[i.part.ysel ? i.part.ysel - 1 : 0];
    o->tra = i.part.tra; o->twa = i.part.twa; o->ewa = i.part.ewa; o->iwa = i.part.iwa;
    o->masa = i.part.masa; o->nxadr = i.part.nxadr;
    o->sh = i.part.shift0 ^ i.part.shift1;
    if (i.part.xsel) f |= DO_XSEL;
    if (i.part.bsel) f |= DO_BSEL;
    if (i.part.negb) f |= DO_NEGB;
    if (i.part.zero) f |= DO_ZERO;
    if (i.part.yrl) f |= DO_YRL;
    if (!i.part.shift1) f |= DO_SAT;
    if (i.part.shift0 & i.part.shift1) f |= DO_SH3;
    if (i.part.ewt) f |= DO_EWT | DO_SHIFT;
    if (i.part.twt) f |= DO_TWT | DO_SHIFT;
    if (i.part.frcl) f |= DO_FRCL | DO_SHIFT;
    if (i.part.iwt) f |= DO_IWT;
    if (p.part.mrd) f |= p.part.nofl ? DO_RD | DO_RDNF : DO_RD;
    else if (p.part.mwt) f |= DO_WR;
    if (i.part.mrd || i.part.mwt) f |= DO_ADDR;
    if (i.part.mwt) f |= DO_MWT | DO_SHIFT;
    if (i.part.nofl) f |= DO_NOFL;
    if (i.part.adreb) f |= DO_ADREB;
    if (i.part.table) f |= DO_TABLE;
    if (i.part.adrl) f |= (f & DO_SH3) ? DO_ADRL | DO_SHIFT : DO_ADRL;
    o->f = f;
  }
}

/* Steps 1 .. cnt-2 of one sample. */
static void dsp_run_decoded(ScspDsp* dsp, struct dsp_reg* r, int cnt, u16* ram16, u32 mdec_ct, u32 ring_mask, u32 rbp12)
{
  s32* const temp = dsp->temp;
  s32 inputs = r->inputs;
  u32 sr = r->shift_reg, read_value = r->read_value, write_value = r->write_value, io_addr = r->io_addr;
  u32 adrs = r->adrs_reg;
  const struct dsp_op* o = &s_op[1];
  const struct dsp_op* const end = &s_op[cnt - 1];

  s_op_exts[0] = dsp->exts[0]; s_op_exts[1] = dsp->exts[1];
  s_op_y[0] = r->frc_reg;
  s_op_y[1] = (u16)((r->y_reg >> 11) & 0x1FFF);
  s_op_y[2] = (u16)((r->y_reg >> 4) & 0x0FFF);

  for (; o != end; o++) {
    const u32 f = o->f;
    const s32 t = sign_x_to_s32(24, temp[(o->tra + mdec_ct) & 0x7F]);
    const s32 y = sign_x_to_s32(13, *o->y);
    s32 in, x, b, s = 0;

    if (__builtin_expect(!(f & DO_HOLD), 1)) inputs = (s32)((u32)*o->in << o->ish);
    in = sign_x_to_s32(24, inputs);
    x = (f & DO_XSEL) ? in : t;
    b = (f & DO_BSEL) ? (s32)sr : t;
    b = (f & DO_NEGB) ? -b : b;
    b = (f & DO_ZERO) ? 0 : b;

    if (f & DO_SHIFT) {
      s = (s32)((u32)sign_x_to_s32(26, sr) << o->sh);
      if (f & DO_SAT) {
        s = s > 0x7FFFFF ? 0x7FFFFF : s;
        s = s < -0x800000 ? -0x800000 : s;
      }
      s &= 0xFFFFFF;
      if (f & DO_TWT) temp[(o->twa + mdec_ct) & 0x7F] = s;
      if (f & DO_EWT) dsp->efreg[o->ewa] = (s16)(s >> 8);
      if (f & DO_FRCL) s_op_y[0] = (f & DO_SH3) ? (u16)(s & 0xFFF) : (u16)(s >> 11);
    }

    sr = ((u32)(((s64)y * x) >> 12) + (u32)b) & 0x3FFFFFF;

    if (f & DO_YRL) {
      r->y_reg = in & 0xFFFFFF;
      s_op_y[1] = (u16)((r->y_reg >> 11) & 0x1FFF);
      s_op_y[2] = (u16)((r->y_reg >> 4) & 0x0FFF);
    }

    if (f & DO_MEM) {
      if (f & DO_IWT) dsp->mems[o->iwa] = read_value;
      if (f & DO_RD) {
        const u16 v = ram16[io_addr];
        read_value = (f & DO_RDNF) ? (u32)(v << 8) : (u32)float_to_int(v);
      }
      else if (f & DO_WR) {
        if (!(io_addr & 0x40000)) ram16[io_addr] = write_value;
      }
      if (f & DO_ADDR) {
        u32 a = (u32)dsp->madrs[o->masa] + o->nxadr;
        if (f & DO_ADREB) a += sign_x_to_s32(12, adrs);
        if (!(f & DO_TABLE)) a = (a + mdec_ct) & ring_mask;
        io_addr = ((a & 0xFFFF) + rbp12) & 0x3FFFF;
        if (f & DO_MWT) write_value = (f & DO_NOFL) ? (u32)(s >> 8) : int_to_float(s);
      }
      if (f & DO_ADRL) adrs = (f & DO_SH3) ? (u16)(s >> 12) : (u16)((in >> 16) & 0xFFF);
    }
  }

  o = end - 1;
  r->inputs = inputs; r->frc_reg = s_op_y[0]; r->adrs_reg = (u16)adrs; r->shift_reg = sr;
  r->read_value = read_value; r->write_value = write_value; r->io_addr = io_addr;
  r->write_pending = (o->f & DO_MWT) ? 1 : 0;
  r->read_pending = ((o->f & (DO_ADDR | DO_MWT)) == DO_ADDR) ? ((o->f & DO_NOFL) ? 2 : 1) : 0;
}

/* Runs all n steps of one sample in a single loop (no call per step). */
void ScspDspRunSample(ScspDsp* dsp, int n, u8 * sound_ram)
{
  const u32 mdec_ct = dsp->mdec_ct;
  const u32 ring_mask = (0x2000 << dsp->rbl) - 1;
  const u32 rbp12 = (u32)dsp->rbp << 12;
  u16* const ram16 = (u16*)sound_ram;
  int i, k;
  if (n > 128) n = 128;
  if (s_np_gen != g_dsp_prog_gen || s_np_n != n) {
    const u32 gen = g_dsp_prog_gen;                   /* latch before reading mpro */
    int c = 0;
    for (i = 0; i < n; i++)
      if (!(i > 1 && dsp->mpro[i] == 0 && dsp->mpro[i - 1] == 0 && dsp->mpro[i - 2] == 0))
        s_np_idx[c++] = (u8)i;
    s_np_cnt = c; s_np_n = n; s_np_gen = gen;
    dsp_decode(dsp, s_np_idx, c);
  }
  {
    struct dsp_reg r;   /* load once, store once */
    dsp_reg_load(&r, dsp);
    k = 0;
    if (s_op_ok && s_op_dsp == dsp) {
      const u32 f = s_op[1].f;
      dsp_step(dsp, &r, dsp->mpro[s_np_idx[0]], ram16, mdec_ct, ring_mask, rbp12);
      k = 1;
      /* Only with the accesses the decoder expects (an older program may have left one pending). */
      if (!r.read_pending == !(f & DO_RD) && !r.write_pending == !(f & DO_WR)) {
        dsp_run_decoded(dsp, &r, s_np_cnt, ram16, mdec_ct, ring_mask, rbp12);
        k = s_np_cnt - 1;
      }
    }
    for (; k < s_np_cnt; k++)
      dsp_step(dsp, &r, dsp->mpro[s_np_idx[k]], ram16, mdec_ct, ring_mask, rbp12);
    dsp_reg_sichern(dsp, &r);
  }
}


int ScspDspAssembleGetValue(char* instruction)
{
   char temp[512] = { 0 };
   int value = 0;
   sscanf(instruction, "%s %d", temp, &value);
   return value;
}

u64 ScspDspAssembleLine(char* line)
{
   union ScspDspInstruction instruction = { 0 };

   char* temp = NULL;

   if ((temp = strstr(line, "tra")))
   {
      instruction.part.tra = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "twt"))
   {
      instruction.part.twt = 1;
   }

   if ((temp = strstr(line, "twa")))
   {
      instruction.part.twa = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "xsel"))
   {
      instruction.part.xsel = 1;
   }

   if ((temp = strstr(line, "ysel")))
   {
      instruction.part.ysel = ScspDspAssembleGetValue(temp);
   }

   if ((temp = strstr(line, "ira")))
   {
      instruction.part.ira = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "iwt"))
   {
      instruction.part.iwt = 1;
   }

   if ((temp = strstr(line, "iwa")))
   {
      instruction.part.iwa = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "table"))
   {
      instruction.part.table = 1;
   }

   if (strstr(line, "mwt"))
   {
      instruction.part.mwt = 1;
   }

   if (strstr(line, "mrd"))
   {
      instruction.part.mrd = 1;
   }

   if (strstr(line, "ewt"))
   {
      instruction.part.ewt = 1;
   }

   if ((temp = strstr(line, "ewa")))
   {
      instruction.part.ewa = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "adrl"))
   {
      instruction.part.adrl = 1;
   }

   if (strstr(line, "frcl"))
   {
      instruction.part.frcl = 1;
   }

   if ((temp = strstr(line, "shift")))
   {
      instruction.part.shift1 = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "yrl"))
   {
      instruction.part.yrl = 1;
   }

   if (strstr(line, "negb"))
   {
      instruction.part.negb = 1;
   }

   if (strstr(line, "zero"))
   {
      instruction.part.zero = 1;
   }

   if (strstr(line, "bsel"))
   {
      instruction.part.bsel = 1;
   }

   if (strstr(line, "nofl"))
   {
      instruction.part.nofl = 1;
   }

   if ((temp = strstr(line, "coef")))
   {
      instruction.part.coef = ScspDspAssembleGetValue(temp);
   }

   if ((temp = strstr(line, "masa")))
   {
      instruction.part.masa = ScspDspAssembleGetValue(temp);
   }

   if (strstr(line, "adreb"))
   {
      instruction.part.adreb = 1;
   }

   if (strstr(line, "nxadr"))
   {
      instruction.part.adreb = 1;
   }

   if (strstr(line, "nop"))
   {
      instruction.all = 0;
   }

   return instruction.all;
}

void ScspDspAssembleFromFile(char * filename, u64* output)
{
   int i;
   char line[1024] = { 0 };

   FILE * fp = fopen(filename, "r");

   if (!fp)
   {
      return;
   }

   for (i = 0; i < 128; i++)
   {
      char * result = fgets(line, sizeof(line), fp);
      output[i] = ScspDspAssembleLine(line);
   }
   fclose(fp);
}

void ScspDspDisasm(u8 addr, char *outstring)
{
   union ScspDspInstruction instruction;

   instruction.all = scsp_dsp.mpro[addr];

   sprintf(outstring, "%02X: ", addr);
   outstring += strlen(outstring);

   if (instruction.all == 0)
   {
      sprintf(outstring, "nop ");
      outstring += strlen(outstring);
      return;
   }

   if (instruction.part.nofl)
   {
      sprintf(outstring, "nofl ");
      outstring += strlen(outstring);
   }

   if (instruction.part.coef)
   {
      sprintf(outstring, "coef %02X ", (unsigned int)(instruction.part.coef & 0x3F));
      outstring += strlen(outstring);
   }

   if (instruction.part.masa)
   {
      sprintf(outstring, "masa %02X ", (unsigned int)(instruction.part.masa & 0x1F));
      outstring += strlen(outstring);
   }

   if (instruction.part.adreb)
   {
      sprintf(outstring, "adreb ");
      outstring += strlen(outstring);
   }

   if (instruction.part.nxadr)
   {
      sprintf(outstring, "nxadr ");
      outstring += strlen(outstring);
   }

   if (instruction.part.table)
   {
      sprintf(outstring, "table ");
      outstring += strlen(outstring);
   }

   if (instruction.part.mwt)
   {
      sprintf(outstring, "mwt ");
      outstring += strlen(outstring);
   }

   if (instruction.part.mrd)
   {
      sprintf(outstring, "mrd ");
      outstring += strlen(outstring);
   }

   if (instruction.part.ewt)
   {
      sprintf(outstring, "ewt ");
      outstring += strlen(outstring);
   }

   if (instruction.part.ewa)
   {
      sprintf(outstring, "ewa %01X ", (unsigned int)(instruction.part.ewa & 0xf));
      outstring += strlen(outstring);
   }

   if (instruction.part.adrl)
   {
      sprintf(outstring, "adrl ");
      outstring += strlen(outstring);
   }

   if (instruction.part.frcl)
   {
      sprintf(outstring, "frcl ");
      outstring += strlen(outstring);
   }

   if (instruction.part.shift1)
   {
      sprintf(outstring, "shift %d ", (int)(instruction.part.shift1 & 3));
      outstring += strlen(outstring);
   }

   if (instruction.part.yrl)
   {
      sprintf(outstring, "yrl ");
      outstring += strlen(outstring);
   }

   if (instruction.part.negb)
   {
      sprintf(outstring, "negb ");
      outstring += strlen(outstring);
   }

   if (instruction.part.zero)
   {
      sprintf(outstring, "zero ");
      outstring += strlen(outstring);
   }

   if (instruction.part.bsel)
   {
      sprintf(outstring, "bsel ");
      outstring += strlen(outstring);
   }

   if (instruction.part.xsel)
   {
      sprintf(outstring, "xsel ");
      outstring += strlen(outstring);
   }

   if (instruction.part.ysel)
   {
      sprintf(outstring, "ysel %d ", (int)(instruction.part.ysel & 3));
      outstring += strlen(outstring);
   }

   if (instruction.part.ira)
   {
      sprintf(outstring, "ira %02X ", (int)(instruction.part.ira & 0x3F));
      outstring += strlen(outstring);
   }

   if (instruction.part.iwt)
   {
      sprintf(outstring, "iwt ");
      outstring += strlen(outstring);
   }

   if (instruction.part.iwa)
   {
      sprintf(outstring, "iwa %02X ", (unsigned int)(instruction.part.iwa & 0x1F));
      outstring += strlen(outstring);
   }

   if (instruction.part.tra)
   {
      sprintf(outstring, "tra %02X ", (unsigned int)(instruction.part.tra & 0x7F));
      outstring += strlen(outstring);
   }

   if (instruction.part.twt)
   {
      sprintf(outstring, "twt ");
      outstring += strlen(outstring);
   }

   if (instruction.part.twa)
   {
      sprintf(outstring, "twa %02X ", (unsigned int)(instruction.part.twa & 0x7F));
      outstring += strlen(outstring);
   }

   if (instruction.part.unknown)
   {
      sprintf(outstring, "unknown ");
      outstring += strlen(outstring);
   }

   if (instruction.part.unknown2)
   {
      sprintf(outstring, "unknown2 ");
      outstring += strlen(outstring);
   }

//   if (instruction.part.unknown3)
 //  {
 //     sprintf(outstring, "unknown3 %d", (int)(instruction.part.unknown3 & 3));
 //     outstring += strlen(outstring);
 //  }
}

void ScspDspDisassembleToFile(char * filename)
{
   int i;
   FILE * fp = fopen(filename, "w");

   if (!fp)
   {
      return;
   }

   for (i = 0; i < 128; i++)
   {
      char output[1024] = { 0 };
      ScspDspDisasm(i, output);
      fprintf(fp, "%s\n", output);
   }

   fclose(fp);
}
