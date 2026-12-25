#!/bin/bash
# make.sh [OUT] : the ray tracing shaders -> as_spv.inc (builder) and rqlib.inc (traversal), in OUT (default: ..). LIBDEF=-DHIGHVA for desktop drivers. F16= (empty): box tests in full precision.
set -e; T=$(dirname $(readlink -f $0)); O=${1:-$T/..}; B=/media/davixpeng/500/claude/prebuilts/android-ndk-r27c/shader-tools/linux-x86_64; W=$(mktemp -d); cd $T
echo "// made by as/make.sh: do not edit" > $W/as.inc
# vulkan1.1: SPIR-V 1.3, for apps' shaders of any version. No --scalar-replacement (part of glslc -O): the 863.1 compiler refuses the result (2026-12-25, "Failed to link shaders")
opt() { $B/spirv-opt --target-env=vulkan1.1 --eliminate-local-single-block --eliminate-local-single-store --ssa-rewrite --simplify-instructions --eliminate-dead-branches --merge-blocks --redundancy-elimination $1 -o $2; }
for f in misc leaf sort ploc wide; do
	$B/glslc --target-env=vulkan1.1 -O0 $f.comp -o $W/$f.0; opt $W/$f.0 $W/$f.spv; $B/spirv-val --target-env vulkan1.1 --scalar-block-layout $W/$f.spv
	python3 -I -c 'import struct,sys; d=open(sys.argv[1],"rb").read(); print("static const uint32_t g_%s[] = {%s};" % (sys.argv[2], ",".join("0x%x" % v for v in struct.unpack("<%dI" % (len(d)//4), d))))' $W/$f.spv $f >> $W/as.inc
done
echo "// made by rqlib.py from rq.glsl: do not edit" > $W/rq.inc
for v in far near; do	# all memory through addresses, or through one texel buffer
	n=; [ $v = near ] && n=-DNEAR
	$B/glslc --target-env=vulkan1.1 -O0 ${F16--DF16} $LIBDEF ${PADS:+-DPADS} $n rqlib.comp -o $W/lib0.spv; opt $W/lib0.spv $W/lib1.spv; python3 -I rqlib.py $v $W/lib1.spv >> $W/rq.inc
done; mkdir -p $O; cp $W/as.inc $O/as_spv.inc; cp $W/rq.inc $O/rqlib.inc; rm -r $W
