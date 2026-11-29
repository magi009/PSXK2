#!/usr/bin/env bash
# Prepara las dependencias de PSX-K2 para Switch 2 (kaiHEN). Ejecutar en tu PC.
set -euo pipefail
cd "$(dirname "$0")"
# En CI (contenedor como root) no hay sudo
SUDO=""; [ "$(id -u)" -ne 0 ] && SUDO="sudo"
: "${DEVKITPRO:?Define DEVKITPRO, p.ej. export DEVKITPRO=/opt/devkitpro}"

# 0) ounce-devkit (libounce + OunceVK + libkaihen) desde el repositorio [ounce] de dkp-pacman
if [ ! -f "$DEVKITPRO/libounce/switch2_rules" ]; then
  echo "Instalando ounce-devkit..."
  curl -fsSLO https://pkg.ouncebrew.org/ounce.gpg
  $SUDO dkp-pacman-key --add ounce.gpg
  $SUDO dkp-pacman-key --lsign-key DFEAE7FA965D1E6C0D41D4D75DB9FDBFA4A4DE29
  # Solo sincronizamos [ounce]: los paquetes de devkitPro ya vienen en su imagen/instalación
  # (y pkg.devkitpro.org a veces rechaza a los servidores de CI con 403)
  CONF="$DEVKITPRO/pacman/etc/pacman.conf"
  awk '/^\[/{ if ($0 != "[options]") exit } { print }' "$CONF" > /tmp/ounce-pacman.conf
  printf '\n[ounce]\nServer = https://pkg.ouncebrew.org\n' >> /tmp/ounce-pacman.conf
  for try in 1 2 3; do
    $SUDO dkp-pacman --config /tmp/ounce-pacman.conf -Sy --noconfirm --needed libounce ouncevk libkaihen && break
    echo "reintento $try..."; sleep 15
  done
  [ -f "$DEVKITPRO/libounce/switch2_rules" ] || { echo "No se pudo instalar ounce-devkit"; exit 1; }
fi
# Entorno de Switch 2 (compiladores, rutas de libounce/OunceVK)
source "$DEVKITPRO/switch2vars.sh"

mkdir -p third_party/lib third_party/imgui_backend

# 1) Núcleo Beetle PSX HW (GPLv2): renderer Vulkan + software, PGXP, escalado interno, CHD
#    (su renderer OpenGL choca con los símbolos GL de OunceVK, así que se desactiva)
if [ ! -d third_party/beetle-psx ]; then
  git clone --depth 1 https://github.com/libretro/beetle-psx-libretro.git third_party/beetle-psx
fi
# Beetle no trae plataforma Switch: añadimos "switch2" antes del bloque de Windows
if ! grep -q 'platform), switch2' third_party/beetle-psx/Makefile; then
  python3 - <<'PY'
p = "third_party/beetle-psx/Makefile"
s = open(p).read()
block = open("compat/beetle-switch2.mk").read()
marker = "# Windows\nelse\n"
assert marker in s, "no se encontró el bloque de Windows en el Makefile de Beetle"
s = s.replace(marker, block + "\n" + marker, 1)
rule = "$(TARGET): $(OBJECTS)\nifeq ($(STATIC_LINKING), 1)"
assert rule in s, "no se encontró la regla de enlace de Beetle"
s = s.replace(rule, "$(TARGET): $(OBJECTS)\nifneq (,$(filter 1,$(STATIC_LINKING) $(STATIC_LINKING_AR)))", 1)
open(p, "w").write(s)
PY
fi

# Beetle escribe la caché de pipelines de Vulkan (4-5 MB) en la SD 3 s después de compilar shaders nuevos,
# en el hilo de emulación: era un tirón de 100-330 ms en mitad del juego. Ahora la escritura la hace un hilo
# de PSX-K2 (psxk2_write_file_async, en core_host.cpp) y la emulación sigue sin esperar.
python3 - <<'PY'
p = "third_party/beetle-psx/rhi/rhi_lib_vulkan.c"
s = open(p).read()
if "psxk2_write_file_async" not in s:
    old = """      path = device_pipeline_cache_path(self, true);
      if (path)
      {
         if (filestream_write_file_atomic(path, buf,"""
    assert old in s, "no se encontró la escritura de la caché de pipelines"
    new = """      path = device_pipeline_cache_path(self, true);
      if (path)
      {
         /* PSX-K2: escritura en segundo plano; el hilo se queda con path y buf */
         int psxk2_rc = psxk2_write_file_async(path, buf, (int64_t)(PIPELINE_CACHE_FILE_HEADER + got));
         if (psxk2_rc > 0)
         {
            self->pipeline_cache_saved_crc  = crc;
            self->pipeline_cache_saved_size = got;
            return;
         }
         if (psxk2_rc == 0)
         {  /* ya hay una escritura en curso: se reintenta en el próximo guardado */
            self->pipeline_cache_dirty = 1;
            free(path);
            free(buf);
            return;
         }
         if (filestream_write_file_atomic(path, buf,"""
    s = s.replace(old, new, 1)
    anchor = "   static void device_pipeline_cache_save(Device *self)\n"
    assert anchor in s, "no se encontró device_pipeline_cache_save"
    decl = ("   /* PSX-K2: 1 = escritura aceptada (el frontend libera path y buf), 0 = ocupado, -1 = hazlo tú */\n"
            "   extern int psxk2_write_file_async(char *path, uint8_t *buf, int64_t len);\n")
    s = s.replace(anchor, decl + anchor, 1)
    open(p, "w").write(s)
PY

# libretro-common no reconoce "sdmc:/..." como ruta absoluta en Switch (solo lo hace en Wii U y Vita), así que
# al abrir un .bin sin .cue el núcleo buscaba "sdmc:/.../roms/sdmc:/.../roms/juego.bin" y no cargaba.
python3 - <<'PY'
p = "third_party/beetle-psx/libretro-common/file/file_path.c"
s = open(p).read()
old = "#elif defined(__wiiu__) || defined(VITA)\n"
if "defined(VITA) || defined(__SWITCH__)" not in s:
    assert old in s, "no se encontró path_is_absolute para Wii U/Vita"
    s = s.replace(old, "#elif defined(__wiiu__) || defined(VITA) || defined(__SWITCH__)\n", 1)
    open(p, "w").write(s)
PY

# Dynarec (Lightrec + GNU Lightning) con el JIT de kaiHEN: la zona que se ejecuta (RX) y la que se
# escribe (staging) están en direcciones distintas. Lightning calcula todo en RX y escribe en staging;
# Lightrec reparte staging y publica cada bloque (ver source/jit_bridge.cpp).
python3 - <<'PY'
import re
B = "third_party/beetle-psx"
def patch(path, pairs, marker):
    p = f"{B}/{path}"
    s = open(p).read()
    if marker in s:
        return
    for old, new in pairs:
        assert old in s, f"{path}: no se encontró {old[:60]!r}"
        s = s.replace(old, new, 1)
    open(p, "w").write(s)

# Lightning (aarch64): única escritura de instrucciones (ii) y único parche de instrucciones (patch_at)
patch("deps/lightning/lib/jit_aarch64-cpu.c", [
    ("#  define ii(i)\t\t\t\t*_jit->pc.ui++ = i",
     "extern long psxk2_jit_delta;   /* PSX-K2: RX - staging */\n"
     "#  define ii(i)\t\t\t\t(*(jit_uint32_t *)((jit_word_t)_jit->pc.ui - psxk2_jit_delta) = (i), _jit->pc.ui++)"),
    ("    } u;\n    u.w = instr;\n    i.w = u.i[0];",
     "    } u;\n    u.w = instr - psxk2_jit_delta;   /* PSX-K2: la instrucción está en staging */\n    i.w = u.i[0];"),
], "psxk2_jit_delta")

# Lightrec: el TLSF trabaja en staging; Lightning recibe la dirección RX; se libera traduciendo; se publica
patch("deps/lightrec/lightrec.c", [
    ("static void * lightrec_alloc_code(struct lightrec_state *state,",
     "extern long psxk2_jit_delta;\nextern void psxk2_jit_publish(void *addr, u32 len);\n\n"
     "static void * lightrec_alloc_code(struct lightrec_state *state,"),
    ("\t\tjit_set_code(code, code_size);", "\t\tjit_set_code((char *)code + psxk2_jit_delta, code_size);"),
    ("\t\tlightrec_realloc_code(state, arena, code, (size_t) new_code_size);",
     "\t\tlightrec_realloc_code(state, arena, (char *)code - psxk2_jit_delta, (size_t) new_code_size);"),
    ("\tif (state->ops.code_inv)\n\t\tstate->ops.code_inv(code, new_code_size);",
     "\tif (state->ops.code_inv)\n\t\tstate->ops.code_inv(code, new_code_size);\n"
     "\tif (has_code_buffer)\n\t\tpsxk2_jit_publish(code, (u32) new_code_size);"),
    ("\t\tlightrec_free_code(state, fn);", "\t\tlightrec_free_code(state, (char *)fn - psxk2_jit_delta);"),
    # La tabla de saltos guarda direcciones RX: no puede ser de 32 bits aunque staging esté por debajo de 4 GB
    ("\t\t\twith_32bit_lut = addr == (u32) addr;", "\t\t\twith_32bit_lut = false; (void) addr;"),
], "psxk2_jit_delta")

# Beetle: sin mmap no hay búfer de código; se usa el de kaiHEN
patch("libretro.c", [
    ("#if defined(HAVE_ASHMEM)\nint memfd;\n#endif", "#if defined(HAVE_ASHMEM) || defined(__SWITCH__)\nint memfd = -1;\n#endif"),
    ("int lightrec_init_mmap(void)\n{\n\tint ret = 0;",
     "int lightrec_init_mmap(void)\n{\n\tint ret = 0;\n#ifdef __SWITCH__\n\treturn 0;   /* PSX-K2: no hay mmap */\n#endif"),
    ("uint8_t     *lightrec_codebuffer = NULL;",
     "uint8_t     *lightrec_codebuffer = NULL;\nextern uint8_t *psxk2_jit_codebuffer(void);"),
    ("   if(psx_mmap > 0)\n   {\n      MainRAM = MultiAccessSizeMem_Attach(psx_mem, RAM_SIZE);",
     "   if (!lightrec_codebuffer)\n      lightrec_codebuffer = psxk2_jit_codebuffer();   /* PSX-K2: JIT de kaiHEN */\n\n"
     "   if(psx_mmap > 0)\n   {\n      MainRAM = MultiAccessSizeMem_Attach(psx_mem, RAM_SIZE);"),
], "psxk2_jit_codebuffer")
PY

# Dynarec sin espejos de RAM: Horizon no deja mapear la misma memoria dos veces, así que Lightrec
# ve un mapa "sub-par" y mandaba cada lectura/escritura por una llamada a C (tan lento como el
# intérprete). Aquí se emite un acceso directo con los espejos resueltos por software: si la
# dirección cae en RAM (0..8 MB, enmascarada a 2 MB) o en el scratchpad se accede en línea; si no,
# se sale del bloque y el acceso se hace por la ruta lenta (LIGHTREC_EXIT_SPGP_SLOW).
python3 - <<'PY2'
B = "third_party/beetle-psx/deps/lightrec"
def patch(path, pairs, marker):
    p = f"{B}/{path}"
    s = open(p).read()
    if marker in s:
        return
    for old, new in pairs:
        assert s.count(old) >= 1, f"{path}: no se encontró {old[:70]!r}"
        s = s.replace(old, new, 1)
    open(p, "w").write(s)

SOFT = r"""
/* PSX-K2: acceso directo con espejos por software para hosts sin espejos de RAM.
 * Con PGXP activo (psxk2_pgxp_inline) cada acceso copia además la sombra de precisión de PGXP
 * en línea, con la misma semántica que pgxp_cpu.c / pgxp_mem.c / pgxp_gte.c, sin pasar por C. */
extern int psxk2_pgxp_inline;
extern void *psxk2_pgxp_user, *psxk2_pgxp_scratch, *psxk2_pgxp_bits, *psxk2_pgxp_cpureg, *psxk2_pgxp_gtereg;
#define PSXK2_PGXP_SZ     28	/* sizeof(PGXP_value) */
#define PGXP_X  0
#define PGXP_Y  4
#define PGXP_Z  8
#define PGXP_FLAGS 12		/* compFlags[0..3] = 12..15 */
#define PGXP_COUNT 16
#define PGXP_VALUE 20
#define PGXP_GFLAGS 24
#define PGXP_LFLAGS 26
#define PGXP_HFLAGS 27
#define PSXK2_PGXP_SCRIDX (0x200000 / 4)	/* ScratchOffset */

static void psxk2_pgxp_copy(jit_state_t *_jit, u8 dst, u8 src, u8 t)
{
	jit_ldxi_l(t, src, 0);  jit_stxi_l(0, dst, t);
	jit_ldxi_l(t, src, 8);  jit_stxi_l(8, dst, t);
	jit_ldxi_l(t, src, 16); jit_stxi_l(16, dst, t);
	jit_ldxi_i(t, src, 24); jit_stxi_i(24, dst, t);
}

static void psxk2_pgxp_zero(jit_state_t *_jit, u8 dst, u8 t)
{
	jit_movi(t, 0);
	jit_stxi_l(0, dst, t);
	jit_stxi_l(8, dst, t);
	jit_stxi_l(16, dst, t);
	jit_stxi_i(24, dst, t);
}

/* Validate(): flags &= (v->value == val) ? ~0 : INV_VALID_ALL; comparación de 32 bits */
static void psxk2_pgxp_validate(jit_state_t *_jit, u8 v, u8 val, u8 t1, u8 t2)
{
	jit_node_t *same;

	jit_ldxi_ui(t2, v, PGXP_VALUE);
	jit_xorr(t2, t2, val);
	jit_lshi(t2, t2, 32);
	same = jit_beqi(t2, 0);
	jit_ldxi_ui(t1, v, PGXP_FLAGS);
	jit_andi(t1, t1, 0xfefefefe);
	jit_stxi_i(PGXP_FLAGS, v, t1);
	jit_patch(same);
}

/* t <- bit "escrita alguna vez" del índice idx (idx se destruye) */
static void psxk2_pgxp_bit(jit_state_t *_jit, u8 t, u8 idx)
{
	jit_rshi_u(t, idx, 5);
	jit_lshi(t, t, 2);
	jit_addi(t, t, (intptr_t)psxk2_pgxp_bits);
	jit_ldr_ui(t, t);
	jit_andi(idx, idx, 31);
	jit_rshr_u(t, t, idx);
}

/* MemBitSet(idx) (idx se destruye) */
static void psxk2_pgxp_bitset(jit_state_t *_jit, u8 idx, u8 t1, u8 t2)
{
	jit_rshi_u(t1, idx, 5);
	jit_lshi(t1, t1, 2);
	jit_addi(t1, t1, (intptr_t)psxk2_pgxp_bits);
	jit_andi(idx, idx, 31);
	jit_movi(t2, 1);
	jit_lshr(t2, t2, idx);
	jit_ldr_ui(idx, t1);
	jit_orr(idx, idx, t2);
	jit_str_i(t1, idx);
}

static bool psxk2_rec_soft_direct(struct lightrec_cstate *cstate,
				  const struct block *block, u16 offset,
				  jit_code_t code, bool is_load,
				  bool is_unsigned, bool invalidate)
{
	struct lightrec_state *state = cstate->state;
	struct regcache *reg_cache = cstate->reg_cache;
	const struct opcode *op = &block->opcode_list[offset];
	union code c = op->c;
	jit_state_t *_jit = block->_jit;
	struct native_register *regs_backup;
	jit_node_t *to_ram, *to_scr, *to_go, *n1, *n2, *n3;
	bool load_delay = is_load && op_flag_load_delay(op->flags) && !cstate->no_load_delay;
	bool pgxp = psxk2_pgxp_inline != 0;
	u8 rs, rt, tmp, tmp2, tmp3, tmp4 = 0, tmp5 = 0, out_reg = 0, flags = REG_EXT;
	intptr_t creg;

	switch (c.i.op) {
	case OP_LB: case OP_LBU: case OP_LH: case OP_LHU: case OP_LW:
	case OP_SB: case OP_SH: case OP_SW: case OP_SWC2:
		break;
	case OP_LWC2:
		/* PGXP: SXY2 (15) mueve la FIFO y 31 no se toca: esos siguen por C */
		if (pgxp && (c.i.rt == 15 || c.i.rt == 31))
			return false;
		break;
	default:
		return false;
	}
	/* Salir del bloque desde un hueco de retardo perdería el salto */
	if (offset > 0 && has_delay_slot(block->opcode_list[offset - 1].c))
		return false;
	if (is_load) {
		if (load_delay || c.i.op == OP_LWC2)
			out_reg = REG_TEMP;
		else if (c.i.rt)
			out_reg = c.i.rt;
		else
			return false;
	}
	creg = (intptr_t)((c.i.op == OP_LWC2 || c.i.op == OP_SWC2) ? psxk2_pgxp_gtereg
								  : psxk2_pgxp_cpureg)
	       + (intptr_t)c.i.rt * PSXK2_PGXP_SZ;

	_jit_note(block->_jit, __FILE__, __LINE__);

	if (!is_load)
		rec_store_invalidate_blocks(cstate, block, offset);

	rs   = lightrec_alloc_reg_in(reg_cache, _jit, c.i.rs, 0);
	tmp  = lightrec_alloc_reg_temp(reg_cache, _jit);
	tmp2 = lightrec_alloc_reg_temp(reg_cache, _jit);
	tmp3 = lightrec_alloc_reg_temp(reg_cache, _jit);
	if (pgxp) {
		tmp4 = lightrec_alloc_reg_temp(reg_cache, _jit);
		tmp5 = lightrec_alloc_reg_temp(reg_cache, _jit);
	}
	if (c.i.imm)
		jit_addi(tmp, rs, (s16)c.i.imm);
	else
		jit_movr(tmp, rs);
	lightrec_free_reg(reg_cache, rs);
	jit_andi(tmp, tmp, 0x1fffffff);

	to_ram = jit_blti_u(tmp, RAM_SIZE << 2);	/* RAM y sus 3 espejos */
	jit_subi(tmp2, tmp, 0x1f800000);
	to_scr = jit_blti_u(tmp2, 0x400);		/* scratchpad */

	/* Ruta fría: E/S, BIOS u otra cosa -> salir y hacerlo por la ruta lenta */
	regs_backup = lightrec_regcache_enter_branch(reg_cache);
	jit_movi(tmp3, c.opcode);
	jit_stxi_i(lightrec_offset(spgp_slow_op), LIGHTREC_REG_STATE, tmp3);
	jit_movi(tmp3, get_ds_pc(block, offset, 0));
	jit_stxi_i(lightrec_offset(spgp_slow_pc), LIGHTREC_REG_STATE, tmp3);
	rec_exit_early(cstate, block, offset, LIGHTREC_EXIT_SPGP_SLOW,
		       get_ds_pc(block, offset, 0));
	lightrec_regcache_leave_branch(reg_cache, regs_backup);

	/* Scratchpad: host = dirección + offset_scratch */
	jit_patch(to_scr);
	if (pgxp) {
		jit_rshi_u(tmp2, tmp2, 2);			/* índice en ScratchMem */
		jit_muli(tmp3, tmp2, PSXK2_PGXP_SZ);
		jit_addi(tmp3, tmp3, (intptr_t)psxk2_pgxp_scratch);
		jit_addi(tmp2, tmp2, PSXK2_PGXP_SCRIDX);	/* índice empaquetado */
	}
	jit_addi(tmp, tmp, state->offset_scratch);
	to_go = jit_b();

	/* RAM: espejos por software (& 2 MB) y se invalida el bloque que hubiera ahí */
	jit_patch(to_ram);
	jit_andi(tmp, tmp, RAM_SIZE - 1);
	if (!is_load && invalidate) {
		jit_andi(tmp2, tmp, (RAM_SIZE - 1) & ~3);
		if (!lut_is_32bit(state))
			jit_lshi(tmp2, tmp2, 1);
		jit_add_state(tmp2, tmp2);
		jit_movi(tmp3, 0);
		if (lut_is_32bit(state))
			jit_stxi_i(lightrec_offset(code_lut), tmp2, tmp3);
		else
			jit_stxi(lightrec_offset(code_lut), tmp2, tmp3);
	}
	if (pgxp) {
		jit_rshi_u(tmp2, tmp, 2);			/* índice en UserMem */
		jit_muli(tmp3, tmp2, PSXK2_PGXP_SZ);
		jit_addi(tmp3, tmp3, (intptr_t)psxk2_pgxp_user);
	}
	jit_addi(tmp, tmp, state->offset_ram);

	jit_patch(to_go);
	/* tmp = host, tmp2 = índice PGXP empaquetado, tmp3 = sombra PGXP en memoria (E) */

	if (is_load) {
		if (is_unsigned)
			flags |= REG_ZEXT;
		rt = lightrec_alloc_reg_out(reg_cache, _jit, out_reg, flags);
		jit_new_node_www(code, rt, tmp, 0);
	} else {
		rt = lightrec_alloc_reg_in(reg_cache, _jit,
					   c.i.op == OP_SWC2 ? REG_TEMP : c.i.rt, 0);
		jit_new_node_www(code, 0, tmp, rt);
	}

	if (pgxp) switch (c.i.op) {
	case OP_LW:
	case OP_LWC2:
		/* ValidateAndCopyMem(&CPU_reg[rt] o &GTE_data_reg[rt], addr, valor) */
		psxk2_pgxp_bit(_jit, tmp, tmp2);
		n1 = jit_bmci(tmp, 1);
		psxk2_pgxp_validate(_jit, tmp3, rt, tmp, tmp2);
		jit_movi(tmp2, creg);
		psxk2_pgxp_copy(_jit, tmp2, tmp3, tmp);
		n2 = jit_b();
		jit_patch(n1);				/* nunca escrita: sombra = 0 */
		jit_movi(tmp2, creg);
		psxk2_pgxp_zero(_jit, tmp2, tmp);
		jit_patch(n2);
		break;

	case OP_LB:
	case OP_LBU:
		/* InvalidLoad: CPU_reg[rt] = Mem; flags = 0 */
		jit_movi(tmp2, creg);
		psxk2_pgxp_copy(_jit, tmp2, tmp3, tmp);
		jit_movi(tmp, 0);
		jit_stxi_i(PGXP_FLAGS, tmp2, tmp);
		break;

	case OP_LH:
	case OP_LHU:
		/* ValidateAndCopyMem16 */
		jit_andi(tmp4, tmp, 2);			/* mitad alta (addr % 4 == 2) */
		psxk2_pgxp_bit(_jit, tmp, tmp2);
		n1 = jit_bmci(tmp, 1);
		/* MaskValidate(E, val en su mitad, 0xffff en su mitad, VALID_0/VALID_1) */
		jit_lshi(tmp4, tmp4, 3);		/* desplazamiento 0 o 16 */
		jit_ldxi_ui(tmp, tmp3, PGXP_VALUE);
		jit_rshr_u(tmp, tmp, tmp4);
		jit_xorr(tmp, tmp, rt);
		jit_andi(tmp, tmp, 0xffff);
		n2 = jit_beqi(tmp, 0);
		jit_rshi_u(tmp2, tmp4, 1);
		jit_movi(tmp, 1);
		jit_lshr(tmp, tmp, tmp2);		/* VALID_0 = 0x1, VALID_1 = 0x100 */
		jit_comr(tmp, tmp);
		jit_ldxi_ui(tmp2, tmp3, PGXP_FLAGS);
		jit_andr(tmp2, tmp2, tmp);
		jit_stxi_i(PGXP_FLAGS, tmp3, tmp2);
		jit_patch(n2);
		jit_movi(tmp2, creg);
		psxk2_pgxp_copy(_jit, tmp2, tmp3, tmp);
		n2 = jit_beqi(tmp4, 0);
		jit_ldxi_i(tmp, tmp2, PGXP_Y);    jit_stxi_i(PGXP_X, tmp2, tmp);
		jit_ldxi_uc(tmp, tmp2, PGXP_HFLAGS); jit_stxi_c(PGXP_LFLAGS, tmp2, tmp);
		jit_ldxi_uc(tmp, tmp2, PGXP_FLAGS + 1); jit_stxi_c(PGXP_FLAGS, tmp2, tmp);
		jit_patch(n2);
		/* y = (x < 0) ? -1.f * sign : 0.f  (comparación en coma flotante hecha con enteros) */
		jit_ldxi_ui(tmp, tmp2, PGXP_X);
		jit_subi(tmp, tmp, 0x80000001);
		jit_andi(tmp, tmp, 0xffffffff);
		jit_movi(tmp4, 0);
		n2 = jit_bgti_u(tmp, 0x7f7fffff);
		jit_movi(tmp4, c.i.op == OP_LH ? 0xbf800000 : 0x80000000);
		jit_patch(n2);
		jit_stxi_i(PGXP_Y, tmp2, tmp4);
		jit_movi(tmp, 0);
		jit_stxi_c(PGXP_HFLAGS, tmp2, tmp);
		jit_stxi_i(PGXP_VALUE, tmp2, rt);
		jit_movi(tmp, 1);
		jit_stxi_c(PGXP_FLAGS + 1, tmp2, tmp);	/* compFlags[1] = VALID */
		n2 = jit_b();
		jit_patch(n1);				/* nunca escrita */
		jit_movi(tmp2, creg);
		psxk2_pgxp_zero(_jit, tmp2, tmp);
		jit_movi(tmp, 0x100);
		jit_stxi_i(PGXP_FLAGS, tmp2, tmp);
		jit_stxi_i(PGXP_VALUE, tmp2, rt);
		jit_patch(n2);
		break;

	case OP_SW:
	case OP_SWC2:
		/* Validate(&R, valor); WriteMem(&R, addr) */
		psxk2_pgxp_bitset(_jit, tmp2, tmp, tmp4);
		jit_movi(tmp, creg);
		psxk2_pgxp_validate(_jit, tmp, rt, tmp2, tmp4);
		psxk2_pgxp_copy(_jit, tmp3, tmp, tmp2);
		break;

	case OP_SB:
		/* InvalidStore: MemBitSet; E.flags = 0; E.count = rt * 1000 + 208 */
		psxk2_pgxp_bitset(_jit, tmp2, tmp, tmp4);
		jit_movi(tmp, 0);
		jit_stxi_i(PGXP_FLAGS, tmp3, tmp);
		jit_movi(tmp, c.i.rt * 1000 + 208);
		jit_stxi_i(PGXP_COUNT, tmp3, tmp);
		break;

	case OP_SH:
		/* MaskValidate(&R, valor, 0xffff, VALID_0); WriteMem16(&R, addr) */
		jit_andi(tmp5, tmp, 2);			/* mitad alta */
		psxk2_pgxp_bitset(_jit, tmp2, tmp, tmp4);
		jit_movi(tmp, creg);			/* R */
		jit_ldxi_ui(tmp2, tmp, PGXP_VALUE);
		jit_xorr(tmp2, tmp2, rt);
		jit_andi(tmp2, tmp2, 0xffff);
		n1 = jit_beqi(tmp2, 0);
		jit_ldxi_ui(tmp2, tmp, PGXP_FLAGS);
		jit_andi(tmp2, tmp2, 0xfffffffe);
		jit_stxi_i(PGXP_FLAGS, tmp, tmp2);
		jit_patch(n1);
		jit_ldxi_ui(tmp2, tmp3, PGXP_VALUE);	/* valor de 32 bits de la sombra */
		n1 = jit_beqi(tmp5, 0);
		jit_ldxi_i(tmp4, tmp, PGXP_X);           jit_stxi_i(PGXP_Y, tmp3, tmp4);
		jit_ldxi_uc(tmp4, tmp, PGXP_LFLAGS);     jit_stxi_c(PGXP_HFLAGS, tmp3, tmp4);
		jit_ldxi_uc(tmp4, tmp, PGXP_FLAGS);      jit_stxi_c(PGXP_FLAGS + 1, tmp3, tmp4);
		jit_andi(tmp2, tmp2, 0xffff);
		jit_ldxi_ui(tmp4, tmp, PGXP_VALUE);
		jit_lshi(tmp4, tmp4, 16);
		jit_orr(tmp2, tmp2, tmp4);
		n2 = jit_b();
		jit_patch(n1);
		jit_ldxi_i(tmp4, tmp, PGXP_X);           jit_stxi_i(PGXP_X, tmp3, tmp4);
		jit_ldxi_uc(tmp4, tmp, PGXP_LFLAGS);     jit_stxi_c(PGXP_LFLAGS, tmp3, tmp4);
		jit_ldxi_uc(tmp4, tmp, PGXP_FLAGS);      jit_stxi_c(PGXP_FLAGS, tmp3, tmp4);
		jit_andi(tmp2, tmp2, 0xffff0000);
		jit_ldxi_ui(tmp4, tmp, PGXP_VALUE);
		jit_andi(tmp4, tmp4, 0xffff);
		jit_orr(tmp2, tmp2, tmp4);
		jit_patch(n2);
		jit_stxi_i(PGXP_VALUE, tmp3, tmp2);
		/* z si es válida */
		jit_ldxi_uc(tmp2, tmp, PGXP_FLAGS + 2);
		n1 = jit_bnei(tmp2, 1);
		jit_ldxi_i(tmp4, tmp, PGXP_Z);
		jit_stxi_i(PGXP_Z, tmp3, tmp4);
		jit_stxi_c(PGXP_FLAGS + 2, tmp3, tmp2);
		jit_patch(n1);
		/* gFlags |= R.gFlags */
		jit_ldxi_us(tmp2, tmp, PGXP_GFLAGS);
		jit_ldxi_us(tmp4, tmp3, PGXP_GFLAGS);
		jit_orr(tmp2, tmp2, tmp4);
		jit_stxi_s(PGXP_GFLAGS, tmp3, tmp2);
		break;
	default:
		break;
	}

	(void)n3;
	lightrec_free_reg(reg_cache, rt);
	lightrec_free_reg(reg_cache, tmp);
	lightrec_free_reg(reg_cache, tmp2);
	lightrec_free_reg(reg_cache, tmp3);
	if (pgxp) {
		lightrec_free_reg(reg_cache, tmp4);
		lightrec_free_reg(reg_cache, tmp5);
	}
	return true;
}

static void rec_store(struct lightrec_cstate *state,
		      const struct block *block, u16 offset,
		      jit_code_t code, jit_code_t swap_code)
{"""

patch("emitter.c", [
    ("static void rec_store(struct lightrec_cstate *state,\n\t\t      const struct block *block, u16 offset,\n\t\t      jit_code_t code, jit_code_t swap_code)\n{", SOFT),
    # store al scratchpad
    ("\t\tif (!state->state->mirrors_mapped) {\n\t\t\trec_io(state, block, offset, true, false);\n\t\t\treturn;\n\t\t}\n\t\trec_store_scratch(",
     "\t\tif (!state->state->mirrors_mapped) {\n\t\t\tif (psxk2_rec_soft_direct(state, block, offset, code, false, false, !no_invalidate))\n\t\t\t\tbreak;\n\t\t\trec_io(state, block, offset, true, false);\n\t\t\treturn;\n\t\t}\n\t\trec_store_scratch("),
    # store directo
    ("\t\trec_io(state, block, offset, true, false);\n\t\treturn;\n\tcase LIGHTREC_IO_DIRECT_HW:\n\t\trec_store_io(",
     "\t\tif (!state->state->mirrors_mapped &&\n\t\t    psxk2_rec_soft_direct(state, block, offset, code, false, false, !no_invalidate))\n\t\t\tbreak;\n\t\trec_io(state, block, offset, true, false);\n\t\treturn;\n\tcase LIGHTREC_IO_DIRECT_HW:\n\t\trec_store_io("),
    # load del scratchpad
    ("\t\tif (!state->state->mirrors_mapped) {\n\t\t\trec_io(state, block, offset, false, true);\n\t\t\treturn;\n\t\t}\n\t\tif (LIGHTREC_FLAGS_GET_IO_MODE(flags) == LIGHTREC_IO_BIOS)",
     "\t\tif (!state->state->mirrors_mapped) {\n\t\t\tif (LIGHTREC_FLAGS_GET_IO_MODE(flags) == LIGHTREC_IO_SCRATCH &&\n\t\t\t    psxk2_rec_soft_direct(state, block, offset, code, true, is_unsigned, false))\n\t\t\t\tbreak;\n\t\t\trec_io(state, block, offset, false, true);\n\t\t\treturn;\n\t\t}\n\t\tif (LIGHTREC_FLAGS_GET_IO_MODE(flags) == LIGHTREC_IO_BIOS)"),
    # load directo
    ("\t\t\trec_load_direct_guarded_io(state, block, offset, code, swap_code, is_unsigned);\n\t\t\tbreak;\n\t\t}\n\t\trec_io(state, block, offset, false, true);",
     "\t\t\trec_load_direct_guarded_io(state, block, offset, code, swap_code, is_unsigned);\n\t\t\tbreak;\n\t\t}\n\t\tif (psxk2_rec_soft_direct(state, block, offset, code, true, is_unsigned, false))\n\t\t\tbreak;\n\t\trec_io(state, block, offset, false, true);"),
], "psxk2_rec_soft_direct")

# Etiquetar como acceso directo también sin espejos (el emisor de arriba lo hace seguro)
patch("lightrec.c", [
    ("\tbool was_tagged = true;\n",
     "\tbool was_tagged = true;\n\textern int psxk2_pgxp_inline;\n"),
    ("\t\tif (flags && !LIGHTREC_FLAGS_GET_IO_MODE(*flags))\n\t\t\t*flags |= LIGHTREC_IO_MODE(LIGHTREC_IO_HW);\n\n\t\tops = map->ops;",
     "\t\tif (flags && !LIGHTREC_FLAGS_GET_IO_MODE(*flags)) {\n"
     "\t\t\t/* PSX-K2: con PGXP la RAM y el scratchpad tienen ops; el emisor\n"
     "\t\t\t * psxk2_rec_soft_direct copia la sombra de PGXP en línea */\n"
     "\t\t\tif (psxk2_pgxp_inline && !(op.i.rs && base == 0x0) &&\n"
     "\t\t\t    (map == &state->maps[PSX_MAP_KERNEL_USER_RAM] ||\n"
     "\t\t\t     map == &state->maps[PSX_MAP_SCRATCH_PAD]))\n"
     "\t\t\t\t*flags |= LIGHTREC_IO_MODE(LIGHTREC_IO_DIRECT);\n"
     "\t\t\telse\n"
     "\t\t\t\t*flags |= LIGHTREC_IO_MODE(LIGHTREC_IO_HW);\n"
     "\t\t}\n\n\t\tops = map->ops;"),
    ("\t\t\telse if (state->mirrors_mapped)\n\t\t\t\t*flags |= LIGHTREC_IO_MODE(LIGHTREC_IO_DIRECT);",
     "\t\t\telse if (1 /* PSX-K2: psxk2_rec_soft_direct protege el caso sin espejos */ || state->mirrors_mapped)\n\t\t\t\t*flags |= LIGHTREC_IO_MODE(LIGHTREC_IO_DIRECT);"),
], "PSX-K2: psxk2_rec_soft_direct protege")
PY2

# PGXP en línea para el dynarec: se exportan las tablas de sombra de PGXP para que el código
# traducido las lea y escriba directamente (ver psxk2_rec_soft_direct), y se activa con PGXP.
python3 - <<'PY3'
R = "third_party/beetle-psx"
def patch(path, pairs, marker):
    p = f"{R}/{path}"
    s = open(p).read()
    if marker in s:
        return
    for old, new in pairs:
        assert old in s, f"{path}: no se encontró {old[:70]!r}"
        s = s.replace(old, new, 1)
    open(p, "w").write(s)

patch("pgxp/pgxp_mem.c", [
    ('#include "pgxp_value.h"\n', '#include "pgxp_value.h"\n#include <stddef.h>\n'),
    ("void PGXP_InitMem()",
     "/* PSX-K2: tablas para el PGXP en línea del dynarec */\n"
     "void *psxk2_pgxp_user = UserMem;\n"
     "void *psxk2_pgxp_scratch = ScratchMem;\n"
     "void *psxk2_pgxp_bits = MemEverWritten;\n"
     "int psxk2_pgxp_inline;\n"
     "_Static_assert(sizeof(PGXP_value) == 28 && offsetof(PGXP_value, flags) == 12 &&\n"
     "               offsetof(PGXP_value, value) == 20, \"PGXP_value cambió: revisar el emisor de PSX-K2\");\n"
     "_Static_assert(USER_MEM_COUNT == 0x200000 / 4, \"ScratchOffset cambió\");\n\n"
     "void PGXP_InitMem()"),
], "psxk2_pgxp_user")

patch("pgxp/pgxp_gte.c", [
    ("PGXP_value* GTE_data_reg = GTE_data_reg_mem;\n",
     "PGXP_value* GTE_data_reg = GTE_data_reg_mem;\nvoid *psxk2_pgxp_gtereg = GTE_data_reg_mem;\n"),
], "psxk2_pgxp_gtereg")

# Actividad del MDEC (vídeos FMV): la protección de rendimiento no actúa mientras hay vídeo
patch("mednafen/psx/mdec.c", [
    ("uint32_t MDEC_DMARead(uint32_t* offs)\n{\n   uint32_t V = 0;\n",
     "unsigned long psxk2_mdec_words;\n"
     "uint32_t MDEC_DMARead(uint32_t* offs)\n{\n   uint32_t V = 0;\n   psxk2_mdec_words++;\n"),
], "psxk2_mdec_words")

patch("mednafen/psx/cpu.h", [
    ("#define LIGHTREC_CODEBUFFER_SIZE 8*1024*1024",
     "/* PSX-K2: el tamaño lo decide el búfer JIT de kaiHEN (jit_bridge.cpp) */\n"
     "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
     "extern unsigned int psxk2_jit_codesize;\n"
     "#ifdef __cplusplus\n}\n#endif\n"
     "#define LIGHTREC_CODEBUFFER_SIZE (psxk2_jit_codesize)"),
], "psxk2_jit_codesize")

patch("pgxp/pgxp_cpu.c", [
    ("PGXP_value* CPU_reg = CPU_reg_mem;\n",
     "PGXP_value* CPU_reg = CPU_reg_mem;\nvoid *psxk2_pgxp_cpureg = CPU_reg_mem;\n"),
], "psxk2_pgxp_cpureg")

patch("mednafen/psx/cpu.c", [
    ("static int lightrec_plugin_init(PS_CPU *self)\n{",
     "extern int psxk2_pgxp_inline;\nstatic int lightrec_plugin_init(PS_CPU *self)\n{"),
    ("   if (PGXP_GetModes() & (PGXP_MODE_MEMORY | PGXP_MODE_GTE))\n",
     "   psxk2_pgxp_inline = (PGXP_GetModes() & (PGXP_MODE_MEMORY | PGXP_MODE_GTE)) != 0;\n"
     "   if (PGXP_GetModes() & (PGXP_MODE_MEMORY | PGXP_MODE_GTE))\n"),
], "psxk2_pgxp_inline")
PY3

# Cabeceras: GL/EGL de OunceVK (preferimos portlibs/switch2) y libounce.
# Vulkan NO: el núcleo usa sus propias cabeceras Khronos (parallel-psx/khronos).
EXTRA_INC="-I$PWD/compat -include $PWD/compat/vk_compat.h"
for h in GL/gl.h EGL/egl.h KHR/khrplatform.h switch.h; do
  f=$( (find "$DEVKITPRO/portlibs/switch2" "$DEVKITPRO/libounce" -path "*/include/$h" 2>/dev/null; \
        find "$DEVKITPRO/portlibs/switch" -path "*/include/$h" 2>/dev/null) | head -1 || true)
  echo "cabecera $h -> ${f:-NO ENCONTRADA}"
  [ -n "$f" ] && EXTRA_INC="$EXTRA_INC -I${f%/$h}"
done
export CFLAGS="${CFLAGS:-} $EXTRA_INC"
export CXXFLAGS="${CXXFLAGS:-} $EXTRA_INC"
echo "EXTRA_INC=$EXTRA_INC"
make -C third_party/beetle-psx clean >/dev/null 2>&1 || true
make -C third_party/beetle-psx -j"$(nproc)" \
     platform=switch2 HAVE_HW=1 HAVE_OPENGL=0 HAVE_VULKAN=1 HAVE_CHD=1 HAVE_LIGHTREC=1 THREADED_RECOMPILER=0
cp third_party/beetle-psx/mednafen_psx_hw_libretro_switch2.a third_party/lib/libbeetlepsx.a

# libkaihen (JIT de kaiHEN): objeto kaihen-jit.o y cabecera kaihen.h
mkdir -p third_party/kaihen/include
KJ=$(find "$DEVKITPRO" -name kaihen-jit.o 2>/dev/null | head -1 || true)
KH=$(find "$DEVKITPRO" -name kaihen.h -path "*/include/*" 2>/dev/null | head -1 || true)
if [ -z "$KJ" ] || [ -z "$KH" ]; then
  echo "libkaihen no está en el devkit: se compila desde ouncebrew/kaihen"
  [ -d third_party/kaihen-src ] || git clone --depth 1 https://github.com/ouncebrew/kaihen.git third_party/kaihen-src
  make -C third_party/kaihen-src/libkaihen build/kaihen-jit.o DEVKITPRO="$DEVKITPRO"
  KJ=third_party/kaihen-src/libkaihen/build/kaihen-jit.o
  KH=third_party/kaihen-src/libkaihen/include/kaihen.h
fi
echo "libkaihen: $KJ / $KH"
cp "$KJ" third_party/lib/kaihen-jit.o
cp -r "$(dirname "$KH")"/. third_party/kaihen/include/

# El núcleo declara punteros globales vkXxx (los rellena con get_instance_proc_addr del frontend)
# con los mismos nombres que las funciones reales de OunceVK (-lvulkan) que usa el frontend.
# Se renombran solo dentro del núcleo a rhi_vkXxx para que no choquen al enlazar.
aarch64-none-elf-nm third_party/beetle-psx/rhi/rhi_lib_vulkan.o \
  | awk '$2 ~ /^[BbDdCcSs]$/ && $3 ~ /^vk[A-Z]/ { print $3 " rhi_" $3 }' | sort -u > third_party/vk-rename.txt
echo "símbolos Vulkan renombrados en el núcleo: $(wc -l < third_party/vk-rename.txt)"
aarch64-none-elf-objcopy --redefine-syms=third_party/vk-rename.txt third_party/lib/libbeetlepsx.a

# 2) Interfaz: Dear ImGui (MIT) con backends OpenGL3 y Vulkan
if [ ! -d third_party/imgui ]; then
  git clone --depth 1 --branch v1.91.5 https://github.com/ocornut/imgui.git third_party/imgui
fi
for f in imgui_impl_opengl3.h imgui_impl_opengl3.cpp imgui_impl_opengl3_loader.h imgui_impl_vulkan.h imgui_impl_vulkan.cpp; do
  cp third_party/imgui/backends/$f third_party/imgui_backend/
done

# 3) stb_image (dominio público) para decodificar portadas PNG/JPG
if [ ! -d third_party/stb ]; then
  git clone --depth 1 https://github.com/nothings/stb.git third_party/stb
fi

# 4) Shaders de antialiasing (GLSL -> SPIR-V embebido en cabeceras)
command -v glslangValidator >/dev/null || { echo "Falta glslangValidator (apt install glslang-tools)"; exit 1; }
mkdir -p third_party/gen
glslangValidator -V --vn spv_fullscreen_vert -o third_party/gen/spv_fullscreen_vert.h shaders/fullscreen.vert
glslangValidator -V --vn spv_present_frag   -o third_party/gen/spv_present_frag.h   shaders/present.frag
glslangValidator -V --vn spv_taa_frag       -o third_party/gen/spv_taa_frag.h       shaders/taa.frag
glslangValidator -V --vn spv_blend_frag     -o third_party/gen/spv_blend_frag.h     shaders/blend.frag
glslangValidator -V --vn spv_pixelscale_frag -o third_party/gen/spv_pixelscale_frag.h shaders/pixelscale.frag
for i in 0 1 2 3 4; do
    glslangValidator -V --vn spv_scalefx${i}_frag -o third_party/gen/spv_scalefx${i}_frag.h shaders/scalefx${i}.frag
done

# 5) libarchive (zip, rar, rar5, 7z) de los portlibs de Switch: misma ABI aarch64/newlib que Switch 2.
#    Se copian sus .a y cabeceras a third_party para no mezclar los include de los dos portlibs.
SWPL="$DEVKITPRO/portlibs/switch"
rm -rf third_party/archive && mkdir -p third_party/archive/include third_party/archive/lib
if [ ! -f "$SWPL/lib/libarchive.a" ]; then
  $SUDO dkp-pacman -S --noconfirm --needed switch-libarchive || true
fi
if [ -f "$SWPL/lib/libarchive.a" ]; then
  cp "$SWPL/include/archive.h" "$SWPL/include/archive_entry.h" third_party/archive/include/
  LIBSPRIV=$(sed -n 's/^Libs.private: *//p; s/^Libs: *//p' "$SWPL/lib/pkgconfig/libarchive.pc" | tr ' ' '\n' | sed -n 's/^-l//p' | sort -u)
  FLAGS="-larchive"
  cp "$SWPL/lib/libarchive.a" third_party/archive/lib/
  for l in $LIBSPRIV; do
    case "$l" in archive|z|nx|m|pthread|c) continue;; esac
    if [ -f "$SWPL/lib/lib$l.a" ]; then cp "$SWPL/lib/lib$l.a" third_party/archive/lib/; FLAGS="$FLAGS -l$l"; fi
  done
  echo "$FLAGS" > third_party/archive/libs.txt
  echo "libarchive: $FLAGS"
else
  echo "AVISO: sin libarchive; los juegos en .zip/.rar/.7z no estarán disponibles"
fi

echo "Listo. Ahora ejecuta: make dist"
