#!/bin/bash
# In the container: translates the three modules into work/gen (never committed).  tools/gen.sh [exe|fg|cg]...
# sub_00421fa0 is the engine's hand-written BoxOnPlaneSide, whose jump table is filled at run time: the port has
# its own (overrides.cpp).
cd /a1 && mkdir -p work/gen && cd work/gen
for m in ${@:-exe fg cg}; do
  case $m in
  exe) /a1/work/tools/scimitar-recomp --image /a1/game/bin/alice.exe --all --parts 24 --weak-imports --override sub_00421fa0 --override sub_004d7208 --resume 418321 --resume 418814 --out exe.cpp ;;
  fg) /a1/work/tools/scimitar-recomp --image /a1/game/bin/fgamex86.dll --all --parts 28 --weak-imports --out fg.cpp ;;
  cg) /a1/work/tools/scimitar-recomp --image /a1/game/bin/cgamex86.dll --all --parts 8 --weak-imports --out cg.cpp ;;
  esac 2>&1 | cut -c1-120
done
