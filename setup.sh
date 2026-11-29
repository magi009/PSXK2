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

echo "Listo. Ahora ejecuta: make dist"
