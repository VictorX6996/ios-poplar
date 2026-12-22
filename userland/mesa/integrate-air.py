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
source = source.replace(anchor, anchor + ", '../../../compiler/air/air_run.c'")
anchor = "    driver_freedreno, idep_xmlconfig, dep_libdrm, idep_air,"
source = source.replace(anchor, anchor + """
    declare_dependency(include_directories : [
      inc_gallium_aux, inc_gallium_winsys_sw, inc_gallium_winsys,
      include_directories('../../drivers'),
    ]),""")
target.write_text(source)
