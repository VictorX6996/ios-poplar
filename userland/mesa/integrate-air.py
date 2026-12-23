import sys
from pathlib import Path


target = Path(sys.argv[1]) / "src/gallium/targets/osmesa/meson.build"
source = target.read_text()
anchor = "    driver_freedreno, idep_xmlconfig, dep_libdrm,"
if source.count(anchor) != 1:
    raise SystemExit("OSMesa Gallium dependency list changed")
source = source.replace(anchor, anchor + " idep_air,")
anchor = "'osmesa_target.c'"
if source.count(anchor) != 1:
    raise SystemExit("OSMesa source list changed")
metal = sorted((Path(__file__).parent / "metal-air").glob("*.c"))
if not metal:
    raise SystemExit("Missing Gallium Metal sources")
sources = ["air/air_run.c"] + ["metal-air/" + p.name for p in metal]
source = source.replace(anchor, anchor + "".join(
    f", '../../../compiler/{name}'" for name in sources))
anchor = "    driver_freedreno, idep_xmlconfig, dep_libdrm, idep_air,"
source = source.replace(anchor, anchor + """
    declare_dependency(include_directories : [
      inc_gallium_aux, inc_gallium_winsys_sw, inc_gallium_winsys,
      include_directories('../../drivers'),
    ]),""")
target.write_text(source)

target = Path(sys.argv[1]) / "src/freedreno/ir3/ir3_shader.c"
source = target.read_text()
anchor = "   int ret = ir3_compile_shader_nir(shader->compiler, shader, v);"
if source.count(anchor) != 1:
    raise SystemExit("IR3 compile entry changed")
source = source.replace(anchor, """   const char *label = shader->nir->info.label;
   bool trace_air = label && !strcmp(label, "poplar-air-test");
   if (trace_air)
      fprintf(stderr, "STAGE10A: IR3 compile begin %s\\n", shader->nir->info.name);
""" + anchor)
anchor = "   assemble_variant(v, shader->nir->info.internal);"
if source.count(anchor) != 1:
    raise SystemExit("IR3 assembly entry changed")
source = source.replace(anchor, anchor + """
   if (trace_air)
      fprintf(stderr, "STAGE10A: IR3 compile and assembly %s %s\\n",
              shader->nir->info.name, v->bin ? "ok" : "failed");""")
target.write_text(source)
