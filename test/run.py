#!/usr/bin/env python3
# Test suite for Shokado and Bento, one function per test. Tests of the 'test' group are checked
# with the tools of a build and need no GPU. Those of 'gpu', 'gpu-vk', 'gpu-gl', and 'gpu-dx' are
# run on the GPU APIs through bento-test. The 'fuzz' group is libFuzzer over every mode of the
# fuzzer. Names or patterns after the group restrict a run to the tests matching them.

import argparse
import fnmatch
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
EXE = '.exe' if os.name == 'nt' else ''
NULL = os.devnull

OUT = BIN = STD = WORK = None
MISSING = set()
# Homebrew installs LLVM keg-only, outside PATH.
LLVM_DIRS = ('/opt/homebrew/opt/llvm/bin', '/usr/local/opt/llvm/bin')
FUZZ_SECONDS = 60
TESTS = {'test': [], 'gpu': [], 'gpu-vk': [], 'gpu-gl': [], 'gpu-dx': [], 'fuzz': []}


class Failed(Exception):
	pass


def fail(message):
	raise Failed(message)


def register(group, name, fn):
	TESTS[group].append((name, fn))


def test(fn):
	register('test', fn.__name__, fn)
	return fn


def gpu(api):
	if callable(api):
		register('gpu', api.__name__, api)
		return api
	return lambda fn: register('gpu-' + api, fn.__name__, fn) or fn


def once(fn):
	done = []

	def call():
		if not done:
			done.append(fn())
		return done[0]
	return call


# Running tools

class Result:
	def __init__(self, args, code, out, err):
		self.args = args
		self.code = code
		self.out = out
		self.err = err

	@property
	def text(self):
		return self.out.decode('utf-8', 'replace')


def run(args, stdin=None, fails=False):
	args = [str(arg) for arg in args]
	done = subprocess.run(args, input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
	result = Result(args, done.returncode, done.stdout, done.stderr.decode('utf-8', 'replace'))
	if fails is not None and (done.returncode != 0) != fails:
		what = 'succeeded' if fails else 'failed with status %d' % done.returncode
		output = (result.text + result.err).strip()
		fail('%s %s%s' % (' '.join(args), what, '\n' + output if output else ''))
	return result


def tool(name):
	return BIN / (name + EXE)


def bto_c(*args, stdin=None, fails=False):
	return run([tool('bto-c'), '-i', OUT, *args], stdin, fails)


def skd_llc(*args, stdin=None, fails=False):
	return run([tool('skd-llc'), *args], stdin, fails)


def skd_opt(*args, stdin=None, fails=False):
	return run([tool('skd-opt'), *args], stdin, fails)


def skd_dis(*args, stdin=None, fails=False):
	return run([tool('skd-dis'), *args], stdin, fails)


def skd_link(*args, stdin=None, fails=False):
	return run([tool('skd-link'), *args], stdin, fails)


def bento_test(*args, fails=False):
	return run([HERE / ('bento-test' + EXE), *args], fails=fails)


def found(name):
	if shutil.which(name):
		return True
	MISSING.add(name)
	return False


def spirv_val(path, env=None, *flags):
	if found('spirv-val'):
		run(['spirv-val', *(['--target-env', env] if env else []), *flags, path])


def spirv_dis(path):
	return run(['spirv-dis', path]).text


def glslang(paths):
	if found('glslangValidator') and paths:
		run(['glslangValidator', *paths])


@once
def dxv_path():
	local = ROOT / '.dxc' / 'bin' / ('dxv' + EXE)
	return os.environ.get('DXV') or (local if local.exists() else shutil.which('dxv'))


def dxv(path):
	if dxv_path():
		run([dxv_path(), path])
	else:
		MISSING.add('dxv')


def llvm():
	return found('llvm-dis') and found('llvm-as')


def llvm_check(module):
	run(['llvm-dis', '-o', module.with_suffix('.ll'), module.with_suffix('.bc')])
	run(['llvm-as', '-o', NULL, module.with_suffix('.ll')])


def metallib(*args):
	return run([sys.executable, ROOT / 'tools' / 'metallib.py', *args]).text


# Files and expectations

def source(case):
	return WORK / 'sweep.bento' if case == 'sweep' else 'cases/%s.bento' % case


def work(name):
	return WORK / name


def write(name, data):
	path = work(name)
	path.parent.mkdir(parents=True, exist_ok=True)
	path.write_bytes(data if isinstance(data, bytes) else data.encode())
	return path


def entries(text):
	return [tuple(item.split(':')) for item in text.split()]


def values(text):
	return text.split()


class Expect:
	def __init__(self, text):
		if isinstance(text, Result):
			text = text.text + text.err
		elif isinstance(text, bytes):
			text = text.decode('utf-8', 'replace')
		self.lines = text.splitlines()

	def matching(self, pattern):
		return [line for line in self.lines if re.search(pattern, line)]

	def has(self, pattern):
		if not self.matching(pattern):
			fail("no line matches '%s'" % pattern)

	def lacks(self, pattern):
		lines = self.matching(pattern)
		if lines:
			fail("'%s' matches '%s'" % (pattern, lines[0].strip()))

	def count(self, pattern, n):
		have = len(self.matching(pattern))
		if have != n:
			fail("'%s' matches %d lines, not %d" % (pattern, have, n))


def expect(text):
	return Expect(text)


def expect_fails(fn, *args, error=None, **kwargs):
	result = fn(*args, fails=True, **kwargs)
	if error:
		expect(result).has(error)
	return result


def expect_says(fn, *args, error, **kwargs):
	expect(fn(*args, fails=None, **kwargs)).has(error)


def expect_same(a, b, what):
	if a != b:
		fail('%s differ' % what)


def expect_equal(have, want, what):
	if have != want:
		fail("%s is '%s', not '%s'" % (what, have, want))


expect.fails = expect_fails
expect.says = expect_says
expect.same = expect_same
expect.equal = expect_equal


def function(ir, name):
	lines = ir.splitlines()
	start = next(i for i, line in enumerate(lines) if line.startswith('fn @%s(' % name))
	end = next((i for i in range(start, len(lines)) if not lines[i]), len(lines))
	return '\n'.join(lines[start:end + 1])


# Building

RAW_AND_OPT = ((), ('--opt',))


def compile(case, *flags, name='test'):
	path = work(name + '.sbc')
	bto_c(*flags, '-o', path, source(case))
	return path


def opt_ir(case):
	return bto_c('--opt', '--ir', '-o', work(case + '.sbc'), source(case)).text


def glsl(case, entry, *flags):
	return bto_c('-o', work('test.sbc'), *flags, '--gen=GLSL', '--entry=' + entry,
		source(case)).out


def piped(case):
	return skd_opt('-', '-o', '-', stdin=bto_c('-o', '-', source(case)).out).out


def link(name, *modules):
	path = work(name + '.sbc')
	skd_link('-o', path, *modules, STD)
	return path


@once
def sweep():
	run([sys.executable, ROOT / 'tools' / 'sweep.py', ROOT / 'std' / 'std.bento',
		work('sweep.bento')])


@once
def modules():
	path = work('modules')
	path.mkdir(parents=True, exist_ok=True)
	for case in ('lib', 'shading', 'consts', 'chain'):
		bto_c('-i', path, '-o', path / (case + '.sbc'), source(case))
	return path


# Lists

SPIRV_ENVIRONMENTS = 'vulkan1.0 vulkan1.1 vulkan1.2 vulkan1.3 vulkan1.4 opengl4.5'.split()
VULKAN_ENVIRONMENTS = [env for env in SPIRV_ENVIRONMENTS if env.startswith('vulkan')]
ES_OPTIONS = ['--gl-shader-integer-functions2', '--gl-integer-dot-product']
GL_OPTIONS = ES_OPTIONS + ['--gl-shader-trinary-minmax']
VK_OPTIONS = ['--vk-shader-integer-functions2', '--vk-shader-trinary-minmax',
	'--vk-shader-integer-dot-product', '--vk-shader-mixed-float-dot-product', '--vk-maintenance9']
ATOMIC_OPTIONS = ['--vk-shader-atomic-float', '--vk-shader-atomic-float2',
	'--vk-shader-atomic-int64', '--vk-shader-subgroup-rotate']
GL_ATOMIC_OPTIONS = ['--gl-shader-atomic-float', '--gl-shader-atomic-float2',
	'--gl-shader-atomic-int64', '--gl-shader-subgroup-rotate']
AIR_ENVIRONMENTS = [item.split(':') for item in '''
	macos13:air64_v25-apple-macosx13.0.0:0x81 macos26:air64_v28-apple-macosx26.0.0:0x81
	ios16:air64_v25-apple-ios16.0.0:0x82 ios26-simulator:air64_v28-apple-ios26.0.0-simulator:0x87
	ios17-macabi:air64_v26-apple-ios17.0.0-macabi:0x86 tvos18:air64_v27-apple-tvos18.0.0:0x83
	xros2:air64_v27-apple-xros2.0.0:0x8b xros1-simulator:air64_v26-apple-xros1.0.0-simulator:0x8c
'''.split()]
CASTS = ('return $0 return $255 return $3000000000 return $1 return $16777216.0 '
	'return $16777217 return $-2 return $44 return $inf return $-9223372036854775808 '
	'return $0x1p64 iadd %r1, $128 iadd %r1, $-128')

TEST_ENTRIES = entries('''
	test:gather.comp test:project.vert build-bools:bools.comp build-logic:logic.comp
	dxil-bools:bools.comp test:tint.frag test:shade.frag raymarch:march.comp raymarch:cover.vert
	raymarch:paint.frag sweep:calls.frag glsl-names:shade.frag glsl-index:main.comp
	spirv-fragment:main.frag ir-constant:paint.frag ir-constant:fill.comp ir-indices:shade.frag
	ir-indices:inlined.frag ir-indices:fill.comp ir-indices:layered.frag ir-indices:samples.frag
	ir-indices:inferred.frag optmem-pure:main.comp optmem-pure:paint.frag optmem-paths:apart.comp
	optmem-paths:dynamic.comp optmem-paths:whole.comp optmem-paths:dead.comp
	optmem-paths:live.comp build-assign:main.comp optfold-fold:main.frag semadiag-dead:main.frag
	optinline-attributes:main.frag optinvert-loops:main.comp optfold-builtins:main.comp
	optbits-reads:reads.comp optsroa-structs:paint.frag optsroa-structs:pose.frag
	optsroa-structs:trace.frag optnarrow-loads:lit.frag optnarrow-loads:full.frag
	optnarrow-loads:carry.frag optnarrow-loads:advance.comp optifconv-ternary:paint.frag
	optifconv-ternary:main.comp glsl-sampled:paint.frag glsl-sampled:simple.frag
	glsl-sampled:layers.frag glsl-sampled:stack.comp glsl-sampled:resolve.frag
	glsl-sampled:single.frag glsl-sampled:copy.comp glsl-sampled:fetch.frag
	spirv-bindings:every.comp spirv-bindless:fetch.frag lower-idot:dots.comp
	lower-classify:tests.comp context-builtin:swap.comp context-builtin:shade.frag
	context-builtin:project.vert context-data:main.comp vertex-clip:cover.vert
	vertex-clip:paint.frag air-kernel:twice.comp air-kernel:ops.comp air-kernel:locals.comp
	air-kernel:loops.comp air-kernel:bare.comp air-kernel:mats.comp air-kernel:products.comp
	air-kernel:fast.comp build-methods:methods.comp build-generic-structs:generic.comp
	build-functions:functions.comp build-const-if:branches.comp build-function-values:values.comp
	build-value-generics:values.comp build-const-for:unrolled.comp build-spreads:spread.comp
	build-walks:walks.comp build-keyed:keyed.comp build-destructure:destructure.comp
	build-bits:bits.comp build-const-fn:computed.comp build-const-builtins:builtins.comp
	build-spaces:spaces.comp build-spaces:fixed.comp air-stage:project.vert air-stage:shade.frag
	sampling:paint.frag sampling:level.comp sampling:stored.frag lower-queries:forms.comp
	context-samples:shade.frag context-samples:fade.frag builtin-outputs:layered.vert
	builtin-outputs:deeper.frag builtin-outputs:shallower.frag
''')
ES_ENTRIES = entries('''
	test:project.vert test:tint.frag test:shade.frag glsl-names:shade.frag glsl-index:main.comp
	glsl-sampled:simple.frag glsl-sampled:single.frag glsl-sampled:fetch.frag
	context-builtin:shade.frag context-builtin:project.vert build-bools:bools.comp
	context-samples:shade.frag context-samples:fade.frag builtin-outputs:deeper.frag
	builtin-outputs:shallower.frag
''')
AIR_ENTRIES = entries('''
	air-kernel:twice air-kernel:late air-kernel:ops air-kernel:locals air-kernel:loops
	air-kernel:bare air-kernel:mats air-kernel:products air-kernel:fast air-stage:project
	air-stage:shade lower-kill:paint lower-kill:tuples air-calls:calls air-calls:paint
	lower-idot:dots build-methods:methods build-generic-structs:generic build-const-if:branches
	build-function-values:values build-value-generics:values build-const-for:unrolled
	build-spreads:spread build-walks:walks build-keyed:keyed build-destructure:destructure
	build-bits:bits build-const-fn:computed build-const-builtins:builtins
	build-functions:functions build-spaces:spaces lower-reals:reals lower-integers:integers
	lower-classify:tests domain-tables:keyed global-constants:tables global-workgroup:scratch
	lower-ranges:ranges lower-floats:floats air-kernel:extremes air-kernel:quick
	air-kernel:transcendental simdgroup:lanes simdgroup-rotate:rotated
	simdgroup-lowered:lowered context-builtin:swap context-data:main dxil-bools:bools
	build-bools:bools dxil-constants:constants dxil-constants:wide spirv-copies:copy
	gradient:march build-spaces:fixed glsl-index:main optnarrow-loads:advance
	lower-sampling:sampling lower-sampling-shapes:shapes lower-sampling-implicit:paint
	lower-sampling-compare:compare lower-sampling-compare-implicit:paint lower-queries:forms
	lower-queries:sizes sampling:joined glsl-sampled:resolve ir-indices:layered
	air-matrices:project air-matrices:shade spirv-bindless:shade spirv-bindless:fetch
	spirv-bindless:join spirv-bindless:bound spirv-bindless:stamp sampling:stored
	context-samples:shade context-samples:fade builtin-outputs:layered builtin-outputs:deeper
	builtin-outputs:shallower
''')
# Entry points using 8-bit buffers, tuples, struct values, references to structs, or math with no
# translation to DXIL yet.
DXIL_MISSING = {'mats', 'tuples', 'transcendental', 'generic', 'functions', 'spaces', 'walks',
	'unrolled', 'destructure', 'context-data:main', 'build-function-values:values',
	'build-bools:bools', 'spirv-copies:copy', 'air-matrices', 'spirv-bindless:bound'}
DXIL_IMAGE_ENTRIES = entries('''
	glsl-sampled:paint glsl-sampled:simple glsl-sampled:layers glsl-sampled:stack
	glsl-sampled:resolve glsl-sampled:single glsl-sampled:copy glsl-sampled:fetch
	spirv-texture:paint spirv-texture:copy spirv-bindless:shade spirv-bindless:fetch
	spirv-bindless:join bindless-heap:direct bindless-mixed:mixed bindless-whole:paint
	bindless-layered:layered sampling:paint sampling:level sampling:stored sampling:joined
	sampling:heaped lower-queries:forms ir-indices:shade ir-indices:inlined ir-indices:fill
	ir-indices:layered ir-indices:samples ir-indices:inferred
''')
LINKED_ENTRIES = entries('''
	lower-integers:integers lower-reals:reals lower-narrow:narrow lower-bytes:narrow
	lower-bitfields:wide
''')
VULKAN_ENTRIES = entries('''
	spirv-texture:paint spirv-texture:copy spirv-bindings:joined sampling:joined
''')
ATOMIC_ENTRIES = entries('''
	atomics:counters atomics-float:floats atomics-float:extremes atomics-int64:wide
	simdgroup:lanes simdgroup-rotate:rotated
''')
DXIL_SIMD_ENTRIES = ATOMIC_ENTRIES + entries('simdgroup-lowered:lowered')


# Errors and warnings expected of a case are written at the end of the line they are reported on,
# as in '// error: MESSAGE', followed by any notes and helps in the same form. Compiling the case
# must report exactly those errors and warnings. Unexpected notes and helps are allowed.

DIRECTIVE = re.compile(r'// (error|warning): ')
NOTE = re.compile(r' // (note|help): ')
REPORTED = re.compile(r'^(.*?):(\d+):\d+: (error|warning|note|help): (.*)$')


def annotations(path):
	wanted = []
	for line, text in enumerate(Path(path).read_text().split('\n'), 1):
		found = DIRECTIVE.search(text)
		if not found:
			continue
		kind, rest = found.group(1), text[found.end():]
		while True:
			note = NOTE.search(rest)
			wanted.append([kind, line, rest[:note.start()] if note else rest])
			if not note:
				break
			kind, rest = note.group(1), rest[note.end():]
	return wanted


def diagnostics(path):
	wanted = annotations(path)
	result = bto_c('-i', modules(), '-o', NULL, path, fails=None)
	failing = any(kind == 'error' for kind, _, _ in wanted)
	problems = []
	if (result.code != 0) != failing:
		problems.append('compiling %s' % ('succeeds' if failing else 'fails'))
	for text in result.err.splitlines():
		reported = REPORTED.match(text)
		have = [reported.group(3), int(reported.group(2)), reported.group(4)] if reported else None
		if reported and reported.group(1) == str(path) and have in wanted:
			wanted.remove(have)
		elif not reported or have[0] in ('error', 'warning'):
			problems.append(text)
	problems += ["%d: wanted '%s'" % (line, message) for _, line, message in wanted]
	if problems:
		fail('\n'.join(problems))


CASES = sorted(Path(HERE / 'cases').glob('*.bento')) + [HERE / 'overlay' / 'overlay.bento']
for case in CASES:
	path = case.relative_to(HERE)
	register('test', case.stem, lambda path=path: diagnostics(path))


@test
def checked():
	compiling = [case.relative_to(HERE) for case in CASES if '// error:' not in case.read_text()]
	bento_test('--compile', *compiling)


@test
def std():
	bento_test('--verify', STD)


@test
def native():
	bento_test('--execute', 'bitset', 'eval', 'except', 'literals', 'vm', 'oom', 'verify')


@test
def piped_ir():
	ir = skd_dis('-', '-o', '-', stdin=piped('test')).out
	expect.same(bto_c('-o', work('test.sbc'), '--ir', '--opt', source('test')).out, ir,
		'the piped and printed IR')


@test
def glsl_entries():
	sweep()
	shaders = []
	for case, entry in TEST_ENTRIES:
		name = entry.split('.')[0]
		out = Path(source(case)).stem + '.' + entry
		code = glsl(case, name, '--opt')
		expect.same(code, glsl(case, name, '--opt', '--image'), 'GLSL through an image')
		expect.same(code, skd_llc('-', '--opt', '--entry=' + name, '-o', '-',
			stdin=piped(case)).out, 'GLSL through the tools')
		shaders += [write(out, code), write('raw.' + out, glsl(case, name))]
	for case, entry in ES_ENTRIES:
		sbc = compile(case, '--opt')
		out = work('es.%s.%s' % (case, entry))
		skd_llc('--es', '--entry=' + entry.split('.')[0], sbc, '-o', out)
		shaders.append(out)
	glslang(shaders)


@test
def sroa_structs():
	for entry in ('paint', 'pose', 'trace'):
		expect(glsl('optsroa-structs', entry, '--opt')).lacks(
			r'^\s+(Surface|Material|Body|Limb|Joint|Ray) r[0-9]+ = r[0-9]+;')


@test
def narrow_loads():
	for entry in ('lit', 'full', 'carry', 'advance'):
		expect(glsl('optnarrow-loads', entry, '--opt')).lacks(
			r'^\s+(Scene|Light|Particle)(\[[0-9]+\])? r[0-9]+ = ')


@test
def ifconv_ternary():
	expect(glsl('optifconv-ternary', 'paint', '--opt')).lacks(r'^\s*if \(')
	expect(glsl('optifconv-ternary', 'main', '--opt')).count(r'^\s*if \(', 3)
	expect(opt_ir('optifconv-ternary')).lacks(r'= select %r[0-9]+, %r[0-9]+, \$1\.0$')


@test
def algebra_numbers():
	ir = expect(opt_ir('optalgebra-numbers'))
	ir.count(r' = fgeq | = fgt ', 2)
	ir.count(r' = flt ', 1)


@test
def algebra_contradictions():
	expect(opt_ir('optalgebra-contradictions')).has(r'store %r[0-9]*, \$128$')


@test
def algebra_split():
	ir = expect(opt_ir('optalgebra-split'))
	ir.lacks(r' = (idiv|udiv|irem|urem) ')
	ir.count(r' = (imule|umule) ', 4)


@test
def algebra_canonical():
	expect(opt_ir('optalgebra-canonical')).count(r' = fcanonicalize ', 1)


@test
def algebra_templates():
	expect(opt_ir('optalgebra-templates')).has(r'store %r[0-9]*, \$0x1\.6a09e6p0$')


@test
def algebra_contract():
	ir = expect(opt_ir('optalgebra-contract'))
	ir.count(r' = fma ', 2)
	ir.count(r' = fneg ', 2)
	ir.lacks(r' = fsub ')
	ir.has(r' = fmul %r[0-9]*, \$-2\.0$')


@test
def memory_paths():
	ir = opt_ir('optmem-paths')
	for fn, loads, stored in (('apart', 0, '58'), ('dynamic', 2, ''), ('whole', 1, ''),
		('dead', 1, ''), ('live', 1, '1')):
		body = expect(function(ir, fn))
		body.count(r' = load ', loads)
		if stored:
			body.has(r'store %r[0-9]*, \$' + stored + r'\.0$')
	expect(function(ir, 'dead')).lacks(r'store %r[0-9]*, \$1\.0$')


@test
def fold_bitcast():
	ir = expect(opt_ir('optfold-bitcast'))
	ir.count(r' = bitcast ', 1)
	ir.has(r'construct \$0\.0, \$1\.0$')
	ir.has(r'return \$3221240832$')
	ir.has(r'return \$97279$')
	ir.has(r'return \$67141632$')
	ir.count(r'construct \$1\.0, \$-2\.0$', 2)


@test
def fold_nonans():
	ir = expect(opt_ir('optfold-nonans'))
	ir.count(r' = (ffloor|fsqrt|frem) ', 3)
	ir.has(r'construct \$0\.0, \$0\.0, \$0\.0, \$2\.0$')
	ir.has(r'return \$0$')


@test
def fold_builtins():
	ir = opt_ir('optfold-builtins')
	main = expect(ir[ir.index('\nfn @main') + 1:])
	main.lacks(r' = (fceil|fround|froundeven|ffract|isign|iabs|ilsb|imsb|umsb|isnan|isinf|isfinite) ')
	main.lacks(r' = (isnormal|fldexp|mtranspose|shuffle|bfi|ibfe|ubfe|fsign|fmin|bitcast) ')


@test
def bits_reads():
	ir = expect(opt_ir('optbits-reads'))
	ir.lacks(r' = (bxor|bor|bfi|fneg|fabs) ')
	ir.count(r' = (ubfe|ibfe) ', 3)


@test
def invert_loops():
	sbc = compile('optinvert-loops', name='invert-loops')
	expect(skd_opt(sbc)).has(r'^invert *7$')


@test
def sroa_base():
	sbc = compile('optsroa-base', '--opt', name='sroa-base')
	expect(skd_dis(sbc, '-o', '-')).count(r'extract %r1, \$[01]', 3)


@test
def build_assign():
	sbc = compile('build-assign', name='build-assign')
	expect(skd_dis(sbc, '-o', '-')).count(r'call @next', 6)


@test
def inline_attributes():
	ir = expect(opt_ir('optinline-attributes'))
	ir.has(r'call @kept')
	ir.lacks(r'call @forced')
	ir.has(r'fast\(allowreassoc, nonans\):')
	ir.has(r'= fma ')


@test
def const_casts():
	ir = bto_c('-o', work('const-casts.sbc'), '--ir', source('const-casts')).text
	folded = re.findall(r'iadd %r1, \$[^ \n]*|return \$[^ \n]*', ir)
	expect.equal(' '.join(folded), CASTS, 'the folded casts')


@test
def dag_structs():
	for opt in RAW_AND_OPT:
		expect.fails(bto_c, *opt, '-o', work('dag.sbc'), source('dag-structs'),
			error=r"type 'S29' is too large")


@test
def const_args():
	ir = expect(opt_ir('const-args'))
	ir.has(r'return \$17$')
	ir.has(r'return \$14$')
	ir.has(r'return \$6\.0$')
	ir.has(r'imul %r\d+, \$3$')


@test
def signed_ranges():
	expect(opt_ir('lower-ranges-signed')).has(r'return \$22$')


@test
def parameter_limit():
	contexts = 'struct C0 { a: u32 }\nstruct C1 { b: u32 }\n'
	for n in (251, 252):
		names = ', '.join('p%d: u32' % i for i in range(n))
		types = ', '.join(['u32'] * n)
		for decl in ('fn g(%s) with (c0: C0, c1: C1) {}' % names, 'type G = fn(%s) with (C0, C1);' % types):
			text = (contexts + decl + '\n').encode()
			if n == 251:
				bto_c('-o', NULL, '-', stdin=text)
			else:
				expect.fails(bto_c, '-o', NULL, '-', stdin=text,
					error='functions can have at most 253 parameters')


@test
def compared_texels():
	sbc = compile('gen-compared-texels', name='texels')
	for target in (['--target=glsl'], ['--target=spirv', '--env=opengl4.5']):
		expect.says(skd_llc, *target, '--entry=main', sbc, '-o', work('texels.out'),
			error=r"can't read texels of the compared")
	skd_llc('--target=spirv', '--entry=main', sbc, '-o', work('texels.spv'))


@test
def rebuilt_in_c():
	cc = os.environ.get('CC') or next((c for c in ('cc', 'clang', 'gcc') if found(c)), None)
	for case in ('test', 'raymarch', 'air-kernel', 'lower-columns'):
		sbc = compile(case, '--opt', name='rebuild')
		skd_llc('--target=bto', sbc, '-o', work('rebuild.c'))
		if cc:
			includes = ['-I' + str(ROOT / 'src' / part) for part in ('bin', 'lib/shokado', 'lib/bento')]
			run([cc, '-std=c11', '-fsyntax-only', *includes, work('rebuild.c')])


# In OpenGL these entry points are generated as SPIR-V 1.3 for the simdgroup builtins in them and
# validated as plain spv1.3.
SPIRV_1_3 = {('test', 'gather.comp'), ('spirv-fragment', 'main.frag'),
	('context-builtin', 'swap.comp')}


@test
def spirv_entries():
	if not found('spirv-val'):
		return
	sweep()
	for case, entry in TEST_ENTRIES:
		name = entry.split('.')[0]
		for opt in RAW_AND_OPT:
			sbc = compile(case, *opt)
			for env in SPIRV_ENVIRONMENTS:
				out = work(name + '.spv')
				skd_llc('--target=spirv', '--env=' + env, '--entry=' + name, sbc, '-o', out)
				opengl = env == 'opengl4.5' and (case, entry) in SPIRV_1_3
				spirv_val(out, 'spv1.3' if opengl else env)


# Atomics, barriers, and simdgroup operations are generated raw and optimized for SPIR-V from 1.3,
# for OpenGL where supported, and for GLSL and GLSL ES. Atomics on floats and 64-bit integers
# require the device option for each. Simdgroup rotation is emulated with shuffles unless the device
# option for it is given.
@test
def atomics():
	shaders = []
	for case, name in ATOMIC_ENTRIES:
		wide = name in ('floats', 'extremes', 'wide')
		for raw, opt in (('raw', ()), ('opt', ('--opt',))):
			sbc = compile(case, *opt, name=raw)
			for env in ('vulkan1.1', 'vulkan1.2', 'vulkan1.3', 'vulkan1.4', 'opengl4.5'):
				opengl = env == 'opengl4.5'
				if opengl and wide:
					continue
				out = work(name + '.spv')
				options = [] if opengl else ATOMIC_OPTIONS
				skd_llc('--target=spirv', '--env=' + env, *options, '--entry=' + name, sbc, '-o', out)
				spirv_val(out, 'spv1.3' if opengl else env)
			out = 'atomic.%s.%s' % (raw, name)
			shaders.append(work(out + '.comp'))
			skd_llc(*GL_ATOMIC_OPTIONS, '--entry=' + name, sbc, '-o', shaders[-1])
			if not wide:
				shaders += [work(out + '.bare.comp'), work(out + '.es.comp')]
				skd_llc('--entry=' + name, sbc, '-o', shaders[-2])
				skd_llc('--es', '--entry=' + name, sbc, '-o', shaders[-1])
	glslang(shaders)


# DXIL is checked the same way, raw and optimized. Simdgroup operations lacking a DXIL instruction
# are lowered to other operations first. Since DXIL has no atomics on floats, those are refused.
@test
def atomics_dxil():
	for case, name in DXIL_SIMD_ENTRIES:
		for opt in RAW_AND_OPT:
			sbc = compile(case, *opt, name='atomic')
			if name in ('floats', 'extremes'):
				expect.says(skd_llc, '--target=dxil', '--entry=' + name, sbc, '-o', NULL,
					error=r'the DXIL target does not have')
				continue
			out = work('atomic.%s.dxil' % name)
			skd_llc('--target=dxil', '--entry=' + name, sbc, '-o', out)
			dxv(out)


# AIR is checked the same way on Metal 3.2, the first release with fences to order atomics, and on
# Metal 4.0, where texture atomics require an offset. Where llvm-dis and llvm-as are found, every
# module is read back and verified with LLVM. Metal has atomics on floats only in device memory and
# atomics on 64-bit integers only as minimums and maximums that return nothing.
@test
def atomics_air():
	for case, name in DXIL_SIMD_ENTRIES:
		for opt in RAW_AND_OPT:
			sbc = compile(case, *opt, name='atomic')
			for env in ('macos15', 'macos26'):
				if name in ('floats', 'extremes', 'wide'):
					expect.says(skd_llc, '--target=air', '--env=' + env, '--entry=' + name, sbc, '-o',
						NULL, error=r'the AIR target does not have')
					continue
				out = work('atomic.%s.%s.metallib' % (env, name))
				skd_llc('--target=air', '--env=' + env, '--entry=' + name, sbc, '-o', out)
				expect(metallib('dump', out)).lacks(r'WRONG')
				if llvm():
					metallib('extract', out, work('air') / env)
					llvm_check(work('air') / env / name)
	sbc = compile('atomics', '--opt', name='atomic')
	expect.says(skd_llc, '--target=air', '--entry=counters', sbc, '-o', NULL,
		error=r'need Metal 3\.2')


# Traces with and without an any_hit function, which may take arguments after the flags, in SPIR-V for every Vulkan release with the
# vk_ray_query option, in DXIL, and in AIR, raw and optimized. Flags passed to a trace are joined
# with the opaque flag of a module without an any_hit function. AIR assumes the geometry types a
# trace doesn't skip. The candidate type is the IR's minus
# one in SPIR-V and DXIL. Traces that are never live together share a ray query. OpenGL and GLSL
# have no ray queries.
@test
def ray_query():
	for opt in RAW_AND_OPT:
		stem = 'ray.opt' if opt else 'ray.raw'
		for case, name in entries('ray-query:cast ray-query:shadow ray-opaque:lit '
			'ray-opaque:bounces ray-opaque:occluded ray-alpha:leaves'):
			sbc = compile(case, *opt, name='%s.%s' % (stem, case))
			for env in VULKAN_ENVIRONMENTS:
				out = work('%s.%s.%s.spv' % (stem, name, env))
				skd_llc('--target=spirv', '--env=' + env, '--vk-ray-query', '--entry=' + name, sbc,
					'-o', out)
				spirv_val(out, env)
			# DXIL can't pass the hit to an any_hit function that isn't inlined yet.
			if opt or case not in ('ray-query', 'ray-alpha'):
				out = work('%s.%s.dxil' % (stem, name))
				skd_llc('--target=dxil', '--entry=' + name, sbc, '-o', out)
				dxv(out)
			out = work('%s.%s.metallib' % (stem, name))
			skd_llc('--target=air', '--entry=' + name, sbc, '-o', out)
			expect(metallib('dump', out)).lacks(r'WRONG')
			if llvm():
				metallib('extract', out, work('air') / stem)
				llvm_check(work('air') / stem / name)
		if llvm():
			text = expect((work('air') / stem / 'bounces.ll').read_text())
			text.count(r'= call .*@air\.allocate_intersection_query', 1)
		if llvm() and opt:
			text = expect((work('air') / stem / 'occluded.ll').read_text())
			text.has(r'i32 255, i32 0, i32 2, i32 2, i32 0, i32 1, i32 1, i32 -1, i32 -1, i32 0, '
				r'i1 false, i1 true\)')
		if found('spirv-dis'):
			text = expect(spirv_dis(work('%s.bounces.vulkan1.2.spv' % stem)))
			queries = {line.split()[1] for line in text.matching(r'OpRayQueryInitializeKHR ')}
			expect_equal(len(queries), 1, 'ray queries of bounces')
	if found('spirv-dis'):
		text = expect(spirv_dis(work('ray.raw.shadow.vulkan1.2.spv')))
		text.has(r'OpRayQueryInitializeKHR %[0-9]+ %[0-9]+ %uint_0 %uint_1 ')
		text.has(r'OpIAdd %uint %[0-9]+ %uint_1$')
		text.has(r'OpRayQueryConfirmIntersectionKHR ')
		text = expect(spirv_dis(work('ray.opt.lit.vulkan1.2.spv')))
		text.has(r'OpRayQueryInitializeKHR %[0-9]+ %[0-9]+ %uint_1 %uint_255 ')
		text.lacks(r'OpRayQueryConfirmIntersectionKHR ')
		text = expect(spirv_dis(work('ray.opt.occluded.vulkan1.2.spv')))
		text.has(r'OpRayQueryInitializeKHR %[0-9]+ %[0-9]+ %uint_533 %uint_255 ')
	sbc = work('ray.raw.ray-query.sbc')
	expect.says(skd_llc, '--target=spirv', '--env=vulkan1.2', '--entry=cast', sbc, '-o', NULL,
		error=r"ray queries need the option 'vk_ray_query'")
	expect.says(skd_llc, '--target=spirv', '--env=opengl4.5', '--entry=cast', sbc, '-o', NULL,
		error=r'OpenGL has no ray queries')
	expect.says(skd_llc, '--entry=cast', sbc, '-o', NULL,
		error=r"the GLSL target does not have 'rayquery'")


# A trace with literal flags that skip boxes has only triangle candidates, and one that makes
# triangles opaque has none, so its any_hit call is dropped.
@test
def ray_candidates():
	ir = expect(opt_ir('ray-alpha'))
	ir.count(r'= rqtype %r[0-9]+, \$0$', 1)
	ir.count(r'= samplelod ', 2)
	ir.count(r'^\s*rqconfirm ', 2)


@test
def simdgroup_broadcast():
	ir = expect(opt_ir('simdgroup'))
	ir.has(r' = simdbroadcast %r[0-9]*, \$5$')
	ir.lacks(r' = simdshuffle %r[0-9]*, \$')
	expect.says(skd_llc, '--target=spirv', '--env=vulkan1.0', '--entry=lanes', work('simdgroup.sbc'),
		'-o', NULL, error=r'simdgroup operations need SPIR-V 1\.3')


@test
def atomic_float_options():
	sbc = compile('atomics-float', '--opt', name='opt')
	for entry in ('floats', 'extremes'):
		expect.says(skd_llc, '--target=spirv', '--env=vulkan1.3', '--entry=' + entry, sbc, '-o', NULL,
			error=r"needs the option 'vk_shader_atomic_float")
		expect.says(skd_llc, '--entry=' + entry, sbc, '-o', NULL,
			error=r"needs the option 'gl_shader_atomic_float")
		expect.says(skd_llc, '--es', *GL_ATOMIC_OPTIONS, '--entry=' + entry, sbc, '-o', NULL,
			error=r'GLSL ES has no atomics on floats')


@test
def simdgroup_rotate():
	sbc = compile('simdgroup-rotate', '--opt', name='opt')
	expect(skd_llc('--entry=rotated', sbc, '-o', '-')).lacks(r'subgroupRotate\(')
	expect(skd_llc('--gl-shader-subgroup-rotate', '--entry=rotated', sbc, '-o', '-')).has(
		r'subgroupRotate\(')


# Separate textures and samplers are generated for Vulkan alone. Piping the module through skd-opt
# into skd-llc must give the same SPIR-V as compiling it directly.
@test
def vulkan_entries():
	for case, name in VULKAN_ENTRIES:
		sbcs = {'raw': compile(case, name='raw'), 'opt': compile(case, '--opt', name='opt')}
		through = skd_llc('-', '--target=spirv', '--entry=' + name, '-o', '-', stdin=piped(case)).out
		for raw, sbc in sbcs.items():
			for env in VULKAN_ENVIRONMENTS:
				out = work('%s.%s.%s.spv' % (raw, name, env))
				skd_llc('--target=spirv', '--env=' + env, '--entry=' + name, sbc, '-o', out)
				spirv_val(out, env)
		expect.same(work('opt.%s.vulkan1.0.spv' % name).read_bytes(), through,
			'SPIR-V through the tools')
		skd_llc('--entry=' + name, sbcs['opt'], '-o', NULL, fails=True)
		skd_llc('--target=spirv', '--env=opengl4.5', '--entry=' + name, sbcs['opt'], '-o', NULL,
			fails=True)


def descriptor_sets(disassembly):
	sets = {}
	bindings = {}
	for line in disassembly.splitlines():
		fields = line.split()
		if 'DescriptorSet' in line and len(fields) > 3:
			sets[fields[1]] = fields[3]
		elif 'Binding' in line and len(fields) > 3:
			bindings[fields[1]] = fields[3]
	return ','.join(sorted('%s %s' % (sets[k], bindings.get(k, '')) for k in sets))


# Every kind of resource is numbered from 0 and then collapsed into the descriptor sets of buffers,
# textures, and samplers by offsetting with the counts of the module.
@test
def spirv_bindings():
	if not found('spirv-dis'):
		return
	sbc = compile('spirv-bindings', name='bindings')
	for name, want in (('every', '0 0,0 1,0 2,0 3,1 0,1 1,1 2'), ('joined', '0 2,1 0,2 0')):
		skd_llc('--target=spirv', '--entry=' + name, sbc, '-o', work(name + '.spv'))
		expect.equal(descriptor_sets(spirv_dis(work(name + '.spv'))), want, 'the sets of ' + name)


# Buffers, textures, and samplers are numbered the same way in Metal. The sampler of a bound sampled
# texture is numbered after the samplers of the module.
@test
def air_bindings():
	if not found('llvm-dis'):
		return
	sbc = compile('spirv-bindings', name='bindings')
	for name, want in (('every', 'buffer 0,buffer 1,buffer 2,buffer 3,sampler 1,texture 0,texture 1,'
		'texture 2'), ('joined', 'buffer 2,sampler 0,texture 0')):
		skd_llc('--target=air', '--entry=' + name, sbc, '-o', work(name + '.metallib'))
		metallib('extract', work(name + '.metallib'), work('slots'))
		module = run(['llvm-dis', '-o', '-', work('slots') / (name + '.bc')]).text
		slots = re.findall(r'"air\.(buffer|texture|sampler)"[^}]*"air\.location_index", i32 ([0-9]*)',
			module)
		expect.equal(','.join(sorted('%s %s' % slot for slot in slots)), want, 'the slots of ' + name)


# Copies between buffers are a load and a store. From SPIR-V 1.4, a struct passed to a function is
# converted between layouts with one OpCopyLogical each way.
@test
def spirv_copies():
	if not found('spirv-dis'):
		return
	sbc = compile('spirv-copies', name='copies')
	skd_llc('--target=spirv', '--env=vulkan1.3', '--opt', sbc, '-o', work('copies.spv'))
	spirv = expect(spirv_dis(work('copies.spv')))
	spirv.count(r'OpCopyLogical', 2)
	spirv.count(r'OpCompositeConstruct', 0)


# Handles read through std::nuri and handles passed to a function are the only ones decorated
# NonUniform.
@test
def bindless_nuri():
	if not found('spirv-dis'):
		return
	sbc = compile('bindless-nuri', name='nuri')
	skd_llc('--target=spirv', '--env=vulkan1.3', sbc, '-o', work('nuri.spv'))
	expect(spirv_dis(work('nuri.spv'))).count(r'OpDecorate.*NonUniform', 4)


@test
def helper_lanes():
	if not found('spirv-dis'):
		return
	sbc = compile('context-samples', name='samples')
	for name, env, helpers, volatiles in (('shade', 'vulkan1.1', 0, 0), ('fade', 'vulkan1.1', 1, 0),
		('fade', 'vulkan1.3', 0, 1)):
		skd_llc('--target=spirv', '--env=' + env, '--entry=' + name, sbc, '-o', work('samples.spv'))
		spirv = expect(spirv_dis(work('samples.spv')))
		spirv.count(r'OpIsHelperInvocationEXT', helpers)
		spirv.count(r'Decorate.*Volatile', volatiles)


# Buffers use the layout of the struct type. OpenGL has std140 constant buffers and std140 or std430
# storage buffers. Vulkan requires a device feature for other layouts. In DXIL, constant buffers are
# read by 16-byte rows.
@test
def layouts():
	sbc = compile('gen-layouts', name='layouts')
	skd_llc('--target=glsl', '--entry=std140', sbc, '-o', work('layouts.comp'))
	for entry in ('std430', 'scalar', 'across', 'bare', 'stored'):
		for target in (['--target=glsl'], ['--target=spirv', '--env=opengl4.5'],
			['--target=spirv', '--env=vulkan1.0']):
			expect.fails(skd_llc, *target, '--entry=' + entry, sbc, '-o', NULL,
				error=r'has no .* buffer for')
	for entry in ('std140', 'std430', 'scalar', 'across', 'bare', 'stored'):
		skd_llc('--target=spirv', '--env=vulkan1.0', '--vk-scalar-block-layout', '--entry=' + entry,
			sbc, '-o', work('layouts.spv'))
		spirv_val(work('layouts.spv'), 'vulkan1.0', '--scalar-block-layout')
		skd_llc('--target=air', '--entry=' + entry, sbc, '-o', work('layouts.air'))
	for entry in ('std140', 'std430', 'scalar', 'bare', 'stored'):
		skd_llc('--target=dxil', '--entry=' + entry, sbc, '-o', work('layouts.dxil'))
		dxv(work('layouts.dxil'))
	skd_llc('--target=spirv', '--env=vulkan1.0', '--vk-uniform-buffer-standard-layout',
		'--entry=std430', sbc, '-o', work('layouts.spv'))
	expect.fails(skd_llc, '--target=dxil', '--entry=across', sbc, '-o', NULL,
		error=r"DXIL has no constant buffer for 'Across' with a field across a 16-byte row")


# OpenGL has only implicit bindless and no heaps.
@test
def opengl_heaps():
	sbc = compile('bindless-whole', name='whole')
	for target in (['--target=glsl'], ['--target=spirv', '--env=opengl4.5']):
		expect.fails(skd_llc, *target, '--entry=paint', sbc, '-o', NULL,
			error=r"OpenGL has no heap for 'Groups'")


# Stored handles are generated for SPIR-V in every environment and for GLSL. Handles bound to an
# entry point cannot be stored. Combined image samplers are for Vulkan alone and are never joined in
# the shader. Samplers stored alone are refused for OpenGL and bindless textures for GLSL ES.
@test
def stored_handles():
	sbcs = {'raw': compile('spirv-bindless', name='raw'),
		'opt': compile('spirv-bindless', '--opt', name='opt')}
	for raw, sbc in sbcs.items():
		for env in SPIRV_ENVIRONMENTS:
			out = work('bindless.%s.%s.spv' % (raw, env))
			skd_llc('--target=spirv', '--env=' + env, '--entry=shade', sbc, '-o', out)
			spirv_val(out, env)
		for mode in ((), ('--vk-combined-image-samplers',)):
			for entry in ('shade', 'fetch', 'join', 'mixed'):
				if mode and entry == 'join':
					continue
				out = work('bindless.%s.%s.spv' % (raw, entry))
				skd_llc('--target=spirv', '--env=vulkan1.2', *mode, '--entry=' + entry, sbc, '-o', out)
				spirv_val(out, 'vulkan1.2')
		skd_llc('--entry=shade', sbc, '-o', work('bindless.%s.frag' % raw))
		for target in ('glsl', 'spirv'):
			skd_llc('--target=' + target, '--entry=bound', sbc, '-o', NULL, fails=True)
	opt = sbcs['opt']
	skd_llc('--target=spirv', '--vk-combined-image-samplers', '--entry=join', opt, '-o', NULL,
		fails=True)
	skd_llc('--target=spirv', '--env=opengl4.5', '--vk-combined-image-samplers', '--entry=shade',
		opt, '-o', NULL, fails=True)
	skd_llc('--target=spirv', '--env=opengl4.5', '--entry=join', opt, '-o', NULL, fails=True)
	expect.fails(skd_llc, '--es', '--entry=fetch', opt, '-o', NULL,
		error=r'GLSL ES has no bindless textures')


# OpSRem is only written for Vulkan with maintenance8. For OpenGL, --vk-maintenance8 is refused.
@test
def signed_remainders():
	sbc = compile('lower-rem', '--opt', name='rem')
	skd_llc('--target=spirv', '--env=opengl4.5', '--vk-maintenance8', '--entry=rems', sbc, '-o', NULL,
		fails=True)
	if not found('spirv-dis'):
		return
	for flags, native in ((['--env=vulkan1.3'], False), (['--env=opengl4.5'], False),
		(['--env=vulkan1.3', '--vk-maintenance8'], True)):
		skd_llc('--target=spirv', *flags, '--entry=rems', sbc, '-o', work('rem.spv'))
		spirv = expect(spirv_dis(work('rem.spv')))
		if native:
			spirv.has(r'OpSRem')
		else:
			spirv.lacks(r'OpSRem')


# demote is emulated for OpenGL unless the driver is said to have it. Asking for it in Vulkan with
# --gl-demote-to-helper-invocation is an error.
@test
def demote():
	sbc = compile('lower-demote', '--opt', name='demote')
	skd_llc('--target=spirv', '--env=vulkan1.3', '--gl-demote-to-helper-invocation', '--entry=paint',
		sbc, '-o', NULL, fails=True)
	emulated = expect(skd_llc('--entry=paint', sbc, '-o', '-'))
	emulated.lacks(r'demote;')
	emulated.has(r'discard;')
	native = expect(skd_llc('--gl-demote-to-helper-invocation', '--entry=paint', sbc, '-o', '-'))
	native.has(r'demote;')
	native.has(r'GL_EXT_demote_to_helper_invocation')
	if not found('spirv-dis'):
		return
	for flags, wanted in ((['--env=opengl4.5'], ()), (['--env=opengl4.5',
		'--gl-demote-to-helper-invocation'], ('OpDemote',)),
		(['--env=vulkan1.3'], ('OpDemote', 'OpTerminateInvocation'))):
		skd_llc('--target=spirv', *flags, '--entry=paint', sbc, '-o', work('demote.spv'))
		spirv = expect(spirv_dis(work('demote.spv')))
		if not wanted:
			spirv.lacks(r'OpDemote')
		for name in wanted:
			spirv.has(name)


# With --vk-descriptor-heap from SPIR-V 1.2, heaps and stored handles are read straight from the
# descriptor heaps in Vulkan. Otherwise the descriptor arrays are indexed. Metal has no heaps yet.
@test
def heaps():
	for case in ('bindless-heap', 'bindless-mixed', 'bindless-whole', 'bindless-layered'):
		sbcs = {'raw': compile(case, name='raw'), 'opt': compile(case, '--opt', name='opt')}
		for raw, sbc in sbcs.items():
			for env in VULKAN_ENVIRONMENTS:
				for heap in ('', '--vk-descriptor-heap'):
					out = work('heap.%s.%s.%s%s.spv' % (case, raw, env, heap))
					skd_llc('--target=spirv', '--env=' + env, *([heap] if heap else []), sbc, '-o', out)
					spirv_val(out, env)
		if found('spirv-dis'):
			heap = 'heap.%s.opt.' % case
			expect(spirv_dis(work(heap + 'vulkan1.0--vk-descriptor-heap.spv'))).lacks('ResourceHeapEXT')
			expect(spirv_dis(work(heap + 'vulkan1.2.spv'))).lacks('ResourceHeapEXT')
			expect(spirv_dis(work(heap + 'vulkan1.2--vk-descriptor-heap.spv'))).has('ResourceHeapEXT')
		expect.fails(skd_llc, '--target=air', sbcs['opt'], '-o', NULL, error=r'Metal has no heap')


# Both heaps are read for a sampled texture joined from a heap texture and a heap sampler.
@test
def heap_samplers():
	sbc = compile('sampling', '--opt', name='opt')
	for env in VULKAN_ENVIRONMENTS:
		out = work('heaped.%s.spv' % env)
		skd_llc('--target=spirv', '--env=' + env, '--vk-descriptor-heap', '--entry=heaped', sbc,
			'-o', out)
		spirv_val(out, env)
	if found('spirv-dis'):
		expect(spirv_dis(work('heaped.vulkan1.0.spv'))).lacks(r'SamplerHeapEXT')
		expect(spirv_dis(work('heaped.vulkan1.2.spv'))).has(r'SamplerHeapEXT')


# Integer dot products are native from SPIR-V 1.6 in Vulkan and lowered everywhere else.
@test
def integer_dots():
	sbc = compile('lower-idot', name='raw')
	for env in SPIRV_ENVIRONMENTS:
		out = work('idot.%s.spv' % env)
		skd_llc('--target=spirv', '--env=' + env, sbc, '-o', out)
		spirv_val(out, env)
	if found('spirv-dis'):
		expect(spirv_dis(work('idot.vulkan1.3.spv'))).has(r'OpSDot')
		expect(spirv_dis(work('idot.vulkan1.2.spv'))).lacks(r'OpSDot')


# isfinite and isnormal are lowered to separate NaN and infinity tests. Tests ruled out by the math
# flags are removed by the optimizer.
@test
def classify():
	raw = expect(skd_llc('--entry=tests', compile('lower-classify', name='raw'), '-o', '-'))
	opt = expect(skd_llc('--entry=tests', compile('lower-classify', '--opt', name='opt'), '-o', '-'))
	raw.count(r'= isnan\(', 4)
	raw.count(r'= isinf\(', 8)
	opt.count(r'= isnan\(', 2)


@test
def es_base_vertex():
	sbc = compile('builtin-outputs', name='outputs')
	expect.says(skd_llc, '--es', '--entry=layered', sbc, '-o', NULL,
		error=r'GLSL ES has no base vertex or base instance')


# AIR libraries compiled directly and piped through the tools must be identical. Every hash is
# checked with metallib.py. When llvm-dis and llvm-as are installed, the raw and optimized modules
# are also read back and verified with LLVM.
@test
def air_entries():
	for case, name in AIR_ENTRIES:
		raw = work('raw.%s.metallib' % name)
		opt = work('%s.metallib' % name)
		skd_llc('--target=air', '--entry=' + name, compile(case, name='raw'), '-o', raw)
		skd_llc('--target=air', '--entry=' + name, compile(case, '--opt', name='opt'), '-o', opt)
		through = skd_llc('-', '--target=air', '--entry=' + name, '-o', '-', stdin=piped(case)).out
		expect.same(opt.read_bytes(), through, 'AIR through the tools')
		expect(metallib('dump', opt)).lacks(r'WRONG')
		if llvm():
			metallib('extract', raw, work('air') / 'raw')
			metallib('extract', opt, work('air'))
			llvm_check(work('air') / 'raw' / name)
			llvm_check(work('air') / name)


# Every AIR entry point is generated with argument buffers too, one per set at the buffer of the
# set's number. Stored handles and handles made from bits index the arrays of set 3 from buffer(3),
# and keep their indices to be stored or converted to bits. Handles bound to the entry point can't
# be stored.
@test
def air_argument_buffers():
	more = entries('''
		ray-query:cast ray-query:shadow ray-opaque:lit air-stored-handles:indexed
		air-stored-handles:paired air-stored-handles:cast air-stored-handles:copied
		air-stored-handles:called air-stored-handles:address''')
	bound = entries('spirv-bindless:bound')
	for case, name in [entry for entry in AIR_ENTRIES if entry not in bound] + more:
		out = work('sets.%s.metallib' % name)
		skd_llc('--target=air', '--argument-buffers', '--entry=' + name, compile(case, '--opt',
			name='sets'), '-o', out)
		expect(metallib('dump', out)).lacks(r'WRONG')
		if llvm():
			metallib('extract', out, work('air') / 'sets')
			llvm_check(work('air') / 'sets' / name)
	if llvm():
		text = expect((work('air') / 'sets' / 'copied.ll').read_text())
		text.has(r'phi \{ ')
		text.has(r'store i64 ')
		text = expect((work('air') / 'sets' / 'called.ll').read_text())
		text.has(r'define internal <4 x float> @fetch[.0-9]*\(i32 %[0-9]+, .*, ptr addrspace\(2\) %[0-9]+\) ')
		expect((work('air') / 'sets' / 'address.ll').read_text()).has(r'ptrtoint ptr addrspace\(1\) ')
	sbc = compile('spirv-bindless', name='sets')
	for case, name in bound:
		expect.says(skd_llc, '--target=air', '--argument-buffers', '--entry=' + name, sbc, '-o', NULL,
			error=r'is bound to the entry point and has no handle to store')
	expect.says(skd_llc, '--target=spirv', '--argument-buffers', '--entry=shade', sbc, '-o', NULL,
		error=r'--argument-buffers is only for the air target')


# Every AIR entry point outside DXIL_MISSING is generated as raw and optimized DXIL too and must
# pass dxv when it is found.
@test
def dxil_entries():
	for case, name in AIR_ENTRIES:
		if {name, case, case + ':' + name} & DXIL_MISSING:
			continue
		raw = work('raw.%s.dxil' % name)
		opt = work('%s.dxil' % name)
		skd_llc('--target=dxil', '--entry=' + name, compile(case, name='raw'), '-o', raw)
		skd_llc('--target=dxil', '--entry=' + name, compile(case, '--opt', name='opt'), '-o', opt)
		dxv(raw)
		dxv(opt)
	sbc = compile('air-kernel', '--opt', name='kernel')
	skd_llc('--target=dxil', '--entry=mats', sbc, '-o', NULL, fails=True)


# In DXIL, clip and cull distances are written in separate rows, raw and optimized. Metal has no
# cull distances.
@test
def clip_distances():
	for opt in RAW_AND_OPT:
		sbc = compile('vertex-clip', *opt, name='clip')
		for name in ('cover', 'paint'):
			skd_llc('--target=dxil', '--entry=' + name, sbc, '-o', work('clip.%s.dxil' % name))
			dxv(work('clip.%s.dxil' % name))
		skd_llc('--target=air', '--entry=paint', sbc, '-o', work('clip.metallib'))
		expect.says(skd_llc, '--target=air', '--entry=cover', sbc, '-o', NULL,
			error=r"Metal has no 'cull_distance'")


# In DXIL, bools in storage buffers are integers of the same width, raw and optimized.
@test
def dxil_bools():
	for opt in RAW_AND_OPT:
		sbc = compile('dxil-bools', *opt, name='bools')
		skd_llc('--target=dxil', '--entry=bools', sbc, '-o', work('bools.dxil'))
		dxv(work('bools.dxil'))


# Matrices, arrays, tables, bools, and 16-bit and 64-bit lanes in constant buffers are laid out by
# the std140 rules in DXIL, raw and optimized.
@test
def dxil_constants():
	for opt in RAW_AND_OPT:
		sbc = compile('dxil-constants', *opt, name='constants')
		for name in ('constants', 'wide'):
			out = work('constants.%s.dxil' % name)
			skd_llc('--target=dxil', '--entry=' + name, sbc, '-o', out)
			dxv(out)


# Images, textures, and stored handles are generated as DXIL too, raw and optimized. Stored handles
# are read from descriptor tables and heap structs from descriptor heaps. Storing or converting a
# handle bound to an entry point is refused.
@test
def dxil_images():
	for case, name in DXIL_IMAGE_ENTRIES:
		for opt in RAW_AND_OPT:
			out = work('images.%s.dxil' % name)
			skd_llc('--target=dxil', '--entry=' + name, compile(case, *opt, name='images'), '-o', out)
			dxv(out)
	sbc = compile('spirv-bindless', '--opt', name='images')
	skd_llc('--target=dxil', '--entry=bound', sbc, '-o', NULL, fails=True)


# Float instructions are given the fast-math flags of the block they are in. Strict and integer
# instructions have none.
@test
def air_fast_math():
	if not found('llvm-dis'):
		return
	sbc = compile('air-kernel', '--opt', name='opt')
	skd_llc('--target=air', '--entry=fast', sbc, '-o', work('fast.metallib'))
	metallib('extract', work('fast.metallib'), work('air'))
	run(['llvm-dis', '-o', work('air') / 'fast.ll', work('air') / 'fast.bc'])
	module = expect((work('air') / 'fast.ll').read_text())
	module.has(r'fdiv nnan nsz contract float')
	module.has(r'fmul reassoc ninf float')
	module.has(r'fmul float %[0-9]*, 3\.0')
	module.has(r'call float @air\.fma\.f32')
	module.lacks(r'add [a-z ]+ i32')


# The operating system of each Metal environment is written in the header and the triple. Unknown
# environments are refused.
@test
def air_environments():
	sbc = compile('air-stage', '--opt', name='stage')
	for env, triple, code in AIR_ENVIRONMENTS:
		out = work(env + '.metallib')
		skd_llc('--target=air', '--env=' + env, '--entry=project', sbc, '-o', out)
		expect(metallib('dump', out)).has('os %s ' % code)
		if found('llvm-dis'):
			metallib('extract', out, work('air'))
			module = run(['llvm-dis', '-o', '-', work('air') / 'project.bc'])
			expect(module).has(re.escape('triple = "%s"' % triple))
	skd_llc('--target=air', '--env=macos12', '--entry=project', sbc, '-o', work('old.metallib'),
		fails=True)


def linked():
	lib = compile('lib', name='lib')
	bto_c('-i', WORK, '-o', work('linked.sbc'), source('linked'))
	return work('linked.sbc'), lib


# A shader is linked with lib.bento and std. The import must resolve and the program must generate.
# Functions called by exported templates must survive optimizing lib.bento first.
@test
def linked_program():
	shader, lib = linked()
	program = link('program', shader, lib)
	skd_llc('--entry=main', program, '-o', work('program.frag'))
	skd_llc('--target=spirv', '--entry=main', program, '-o', work('program.spv'))
	spirv_val(work('program.spv'))
	program = link('program', shader, compile('lib', '--opt', name='lib'))
	skd_llc('--entry=main', program, '-o', work('program.frag'))


# Features linked from the module exporting them become one global each and have no value until the
# IR is instantiated with them.
@test
def linked_features():
	shading = compile('shading', name='shading')
	bto_c('-i', WORK, '-o', work('features.sbc'), source('features'))
	program = link('program', work('features.sbc'), shading)
	expect(skd_dis(program, '-o', '-')).count(r'^global @shading::Lighting', 1)
	expect.fails(skd_llc, '--target=spirv', program, '-o', NULL,
		error=r"'Quality' has no value until the IR is instantiated with it")


# Compile-time reads of features stay in the module until values are given to skd-llc with
# --feature.
@test
def feature_values():
	sbc = compile('features-const', '--opt', name='features-const')
	expect(skd_dis(sbc, '-o', '-')).count(r'if\.const|loop\.const', 4)
	expect(skd_llc('--target=glsl', '--opt', '--feature=Lighting.Shadows=true',
		'--feature=Lighting.Passes=3', sbc, '-o', '-')).has(r'= 23\.5')
	expect(skd_llc('--target=glsl', '--opt', '--feature=Lighting.Shadows=false',
		'--feature=Lighting.Passes=1', sbc, '-o', '-')).has(r'= 2\.5')
	expect.fails(skd_llc, '--feature=Lighting.Shadows=true', '--feature=Lighting.Passes=9', sbc,
		'-o', NULL, error=r"expected a value of 'PassCount' for 'Lighting.Passes' but found 9")
	expect.fails(skd_llc, '--feature=Lighting.Shadows=true', '--feature=Lighting.Passes=abc', sbc,
		'-o', NULL, error=r"expected a value of 'PassCount' for 'Lighting.Passes' but found 'abc'")
	for steps in ('abc', '0x', '12z', '_', '0x_'):
		bto_c('--steps=' + steps, source('features-const'), '-o', NULL, fails=True)
	expect.fails(skd_llc, '--feature=Lighting.Shadows=true', sbc, '-o', NULL,
		error=r"'Lighting.Passes' is not given")
	expect.fails(skd_llc, '--feature=Lighting.Shadowz=true', '--feature=Lighting.Passes=3', sbc,
		'-o', NULL, error=r"'Lighting' has no field 'Shadowz'")
	expect.fails(skd_llc, '--feature=Lighting.Passes=3', '--feature=Lighting.Passes=1', sbc,
		'-o', NULL, error=r"'Lighting.Passes' already supplied a value")
	expect.fails(skd_llc, '--feature=Shading.Toon=true', sbc, '-o', NULL,
		error=r"undeclared feature 'Shading'")


# Calls of const fns compiled against an older module must be compile errors, never misreads.
@test
def stale_const_fn():
	compile('consts', name='consts')
	bto_c('-i', WORK, '-o', work('chain.sbc'), source('chain'))
	older = Path(source('consts')).read_text()
	older = older.replace('doubled(n: u32) -> u32', 'doubled(n: i32) -> i32')
	older = older.replace('high: u32,', 'top: u32,')
	bto_c('-o', work('consts.sbc'), write('consts.bento', older))
	stale = expect(bto_c('-i', WORK, '-o', NULL, source('semacheck-const-import'), fails=True))
	stale.has(r"error: 'consts' doesn't export 'doubled' as")
	stale.has(r"error: 'consts' doesn't export 'spread' as")
	stale.has(r"error: 'consts::Pair' is defined differently by two modules")


# Linking must fail for a struct defined differently by an importer and by the module exporting it.
@test
def stale_struct():
	shader, _ = linked()
	lib = Path(source('lib')).read_text().replace('direction', 'towards')
	bto_c('-o', work('stale.sbc'), write('lib.bento', lib))
	expect.fails(skd_link, '-o', NULL, shader, work('stale.sbc'), STD,
		error=r"'lib::Light' is defined differently by two modules")


@test
def refused_targets():
	sbc = compile('test', '--opt')
	skd_llc('--es', '--entry=gather', sbc, '-o', NULL, fails=True)
	skd_llc('--spirv=1.3', '--entry=tint', sbc, '-o', NULL, fails=True)
	skd_llc('--es', '--target=spirv', '--entry=tint', sbc, '-o', NULL, fails=True)


# Builtins written as functions in std are generated for every target with std linked in.
@test
def linked_builtins():
	for case, name in LINKED_ENTRIES:
		for opt in RAW_AND_OPT:
			program = link('linked', compile(case, *opt, name='one'))
			shaders = [work(name + '.comp'), work('ext.%s.comp' % name)]
			skd_llc('--entry=' + name, program, '-o', shaders[0])
			skd_llc(*GL_OPTIONS, '--entry=' + name, program, '-o', shaders[1])
			if name != 'wide':
				shaders += [work('es.%s.comp' % name), work('es.ext.%s.comp' % name)]
				skd_llc('--es', '--entry=' + name, program, '-o', shaders[2])
				skd_llc('--es', *ES_OPTIONS, '--entry=' + name, program, '-o', shaders[3])
			glslang(shaders)
			for env in SPIRV_ENVIRONMENTS:
				options = GL_OPTIONS if env == 'opengl4.5' else VK_OPTIONS
				for extra in ([], options):
					out = work(name + '.spv')
					skd_llc('--target=spirv', '--env=' + env, *extra, '--entry=' + name, program, '-o', out)
					spirv_val(out, env, *(['--allow-vulkan-32-bit-bitwise'] if extra else []))
			for env in ('macos13', 'macos14', 'macos26'):
				skd_llc('--target=air', '--env=' + env, '--entry=' + name, program, '-o',
					work(name + '.metallib'))
			skd_llc('--target=dxil', '--entry=' + name, program, '-o', work(name + '.dxil'))


@test
def es_reals():
	program = link('linked', compile('lower-reals', '--opt', name='one'))
	es = expect(skd_llc('--es', '--entry=reals', program, '-o', '-'))
	es.has(r'^#extension GL_OES_gpu_shader5 : require')
	es.has(r'precise ')


@test
def depth():
	run([sys.executable, ROOT / 'tools' / 'depth.py', tool('bto-c'), work('depth.bento')])


# Running on the GPU. Values read back by each API are compared by bento-test.

def compute(case, *args, expect):
	bento_test('--compute', *args, source(case), '--expect', *[str(value) for value in expect])


def graphics(case, *args):
	bento_test('--graphics', *args, source(case))


def repeat(text, times):
	return values(text) * times


def atomic_value(lane):
	cell = lane % 16
	table = {0: 64, 13: 64, 1: 1, 2: lane, 3: 100 + lane, 4: 5, 5: 10, 6: 63, 15: 63, 7: 42, 8: 32,
		9: 65535, 10: 192, 11: 872, 12: (63 - lane) * 3, 14: 8}
	return table[cell]


def float_atomic_value(lane):
	table = {0: '32', 1: '%d.%d' % (lane * 3 // 2, lane % 2 * 5), 2: '2.5', 3: '16', 4: '128',
		5: '2016', 6: '5', 7: '0'}
	return table[lane % 8]


ATOMICS = [atomic_value(i % 64) for i in range(128)]
FLOAT_ATOMICS = [float_atomic_value(i % 64) for i in range(128)]
SIMDGROUP = repeat('1 1 1 4 1 7 1 1 255 1 1 1 30 20 1 1', 8)
ROTATE = repeat('1 1 1 7', 32)
DATA = [3 * i + 1 for i in range(64)] + [3 * i for i in range(64)] + [3] * 64
WIDE_ATOMICS = repeat('1 1 1 1', 16)
LOWERED = repeat('1 1 1 1 1 1 1 1 1 67 96 1 1 1 1 1', 8)
INTEGERS = values('''
	16777088 15 10033945 0 384 16776960 10033945 16776960 16776575 128 14657207 16776961 16776575 17 0
	16776961 16777088 128 128 128 16776960 16776960 16776960 16776960 16776575 16776976 14657207 2
	16776575 17 2120116 16776961 192 7 13405452 0 192 135 13405580 128 192 8 13405452 0 192 136
	13405580 128 255 200 16722261 16776960 255 71 12290808 0 255 199 989625 16776968 260 70 12225526
	128 16646399 16776975 9728515 16776960 16646399 16777215 9728701 16777215 16646394 16776976
	9663259 16777088 16646394 16777184 9663393 16777087 16646394 16777104 9663261 16777088 16646394
	16777104 9663261 16777088 23 2 12 32 1 31 20 1 16777214 9 8797554 16776960 4194304 16776961
	6110054 128 1 0 8 0 22 1 0 31 8 4 1 0 32 12 12 32 16776959 72 96350 16776960 16384 16777024
	7232819 1 5 144 14465638 128 5 16777088 12345678 1 16777087 16777088 16711935 1 16777087
	16776960 14465638 16776960 512 16776960 12345678 16776960 512 144 16711935 128 327680 16777215
	16750744 257 327680 16777184 16750844 510 393215 65330 16711785 506 360447 16744270 8355917
	8388992 3952 4186 937 4202 1392 1370 681 1386 3 16760976 16699481 16777088 515 20335 5976 127
	16677 6635 4023543 22392 384 143 10033945 128 16776575 17 14657079 16776961 16646144 16777031
	7035732 0 16646144 16777160 3143929 16776960 16719999 65392 12364174 16711904 16776967 0 16777205
	16776960 504 0 266 511 9 0 3 0 30 30 23 16776960 2 31 23 31 16777087 16777103 12345678 1
''')
REALS = values('''
	0.3100000023841858 0 1 0.7300000190734863 10401901 12582720 4194239 3858806 1 1 129 1
	0.3100000023841858 -1.5 -0.125 -2 1.100000023841858 2 8 0.8600000143051147 0.5600000023841858
	0.44999998807907104 3 0.7300000190734863 8 10 11 9 1610 1221 2471 1869 3631 100000 750 7244 827
	1000 0 750 562 0 -1000 -661 404 158 -364 -839 531 909 -125 758 847 -416 992 652 1635770 15727746
	2097996 901739 8681693 7863872 10420646 10935564 7274 4064 51231 1751 6145371 3997644 15138867
	61202 34213 146080 73343 116246 48454 -117926 -109980 109002 54608 93825 323 98571 148 1785 552
	869 13558 48640 16896 14807 0.00157928466796875 0.09478759765625 6.109476089477539e-05 1.875
	935745 425959 6746137 15166779 1871747 786380 13369395 56182 11413481 16744574 32527 1334558
	6049747 16711935 65535 2669117 74016 -58898 -109921 99764 36863 181490 55255 89804 11022 -16168
	-30000 29727 5511 31917 15000 24864 8074446 48704 17072 14760429 6 95 0 7125 1194 300 3178 1792
	1065 2214 -42 867 -1065 -2214 42 -867 1571 1571 -1571 1571 305 -1195 1818 677 1373 916 2887 1763
	93 -485 1472 223
''')
NARROW = values('''
	65535 65535 65535 65535 64768 0 0 65534 65535 65535 65535 65535 64768 65519 22858 65534
	32896 32775 36339 32768 32896 32776 36339 32768 510 15 18156 0 515 14 18411 0
	5 65519 29519 65535 8 1 7 16 255 2048 29318 65535 6 0 0 15
	0 0 0 16 65280 8 20065 65535 5 16 255 0 65280 65535 47768 65535
	512 65535 24910 1 256 15 7142 0 -768 17 32767 -2 -32768 -17 -32768 -1
	768 17 42678 2 128 7 3571 0 128 8 3571 0 -2 -1 -6754 -1
	3 -2 -6499 -1 5 -17 29519 -1 8 1 7 16 255 2048 29318 -1
	6 0 0 15 0 0 0 16 -256 8 20065 -1 -256 -1 -17768 -1
	512 16 24910 1 5 -1 255 0 9 -12 269 -3
''')
LOGIC = repeat('6 14', 2) + repeat('4 11', 30)
COLUMNS = values('''
	2819.25 2729.875 3116.5 3979.125 5317.75 7132.375 9423 12189.625 15432.25 19150.875 23345.5
	28016.125 33162.75 38785.375 44884 51458.625 58509.25 66035.875 74038.5 82517.125 91471.75
	100902.375 110809 121191.625 132050.25 143384.875 155195.5 167482.125 180244.75 193483.375
	207198 221388.625 236055.25 251197.875 266816.5 282911.125 299481.75 316528.375 334051
	352049.625 370524.25 389474.875 408901.5 428804.125 449182.75 470037.375 491368 513174.625
	535457.25 558215.875 581450.5 605161.125 629347.75 654010.375 679149 704763.625 730854.25
	757420.875 784463.5 811982.125 839976.75 868447.375 897394 926816.625
''')
DXIL_BOOLS = repeat('96 69 8 49 2 3 162 131', 8)


def memory_value(i):
	lane = i % 64
	reading = i // 64
	k = (i - lane + (lane + 1) % 64) % 4
	if reading == 0:
		return [8, 8, 120][i % 3]
	elif reading == 1:
		return (k + 1) * (k + 3) if k % 2 == 0 else k + 3
	elif reading == 2:
		return i - lane + (lane + 1) % 64
	elif reading == 3:
		return (i % 2) * 3 + i % 3 + 1
	elif reading == 4:
		return lane % 8 * 8 + lane // 8
	return [103, 107][i % 2]


DXIL_MEMORY = [memory_value(i) for i in range(384)]
BOOLS = repeat('40 14 40 30 98 71 114 71', 8)
BITFIELDS = values('188 84 61455 22136 242 92 120 0 1 376 85')
BYTES = values('''
	0 255 230 255 0 0 0 254 5 255 255 255 0 239 74 254
	0 135 115 128 0 136 115 128 0 15 46 0 5 14 45 0
	5 239 79 255 0 1 4 8 0 8 114 255 8 0 0 7
	0 0 0 8 0 8 78 255 0 16 78 0 5 255 255 255
	0 255 152 1 0 15 -26 0 0 17 127 -2 5 -17 -128 -1
	0 17 182 2 0 7 -13 0 0 8 -13 0 0 -1 -32 -1
	5 -2 -33 -1 5 -17 79 -1 0 1 4 8 0 8 114 -1
	8 0 0 7 0 0 0 8 0 8 78 -1 0 -1 -104 -1
	5 16 78 1 0 -1 -1 0 9 -12 269 -3
''')


@gpu
def gradient():
	graphics('gradient')


@gpu
def raymarch():
	graphics('raymarch')


@gpu
def sampling_implicit():
	graphics('lower-sampling-implicit')


@gpu
def compare_implicit():
	graphics('lower-sampling-compare-implicit')


@gpu
def vertex_bases():
	graphics('vertex-bases', '--first', '4')


@gpu
def vertex_clip():
	graphics('vertex-clip')


@gpu
def context_data():
	compute('context-data', expect=DATA)


@gpu
def queries():
	compute('lower-queries', expect=values('''
		8 8 4 4 1 1 4 8 8 2 2 4 8 8 3 4 4 3 8 8 2 2 4 4 8 8 4 4 4 4 8 8 2 1 1 2 8 8 4 4
	'''))


@gpu
def kernel():
	compute('air-kernel', expect=range(0, 20, 2))


@gpu
def calls():
	compute('dxil-calls', expect=range(122, 3153, 202))


@gpu
def sampling():
	compute('lower-sampling', expect=values('''
		0 0 0 1 0 0 1 1 0 0 3 1 0 1 1 0 1 1 0 0 1 1 0 1 0 0 1 1 0 1 1 1 0 0 2 1 2 2 1 1 0 1 0 2 1 2 1 2
		2 1 0 1 1 0 1 1 0 0 3 1 2 3 3 2 2 2 1 1 3 2 0 1 1 0 1 1 1 1 1 1 0 0 2 1 3 3 2 2 1 2 1 3 4 2 1 3
		4 2 0 1 2 1 1 1 0 0 3 1 4 5 5 4 3 3 2 2 5 3 0 1 2 1 1 1 2 2 1 1 1 0 2 1 4 4 3 3 2 3 2 4 7 2 1 4
		6 3 0 1 3 1 1 1 0 0 3 1 6 7 7 6 4 4 3 3 7 4 0 1 3 1 1 1 3 2 1 1 1 0 2 1 5 5 4 4 3 4 3 5 10 2 1 5
	'''))


@gpu
def sampling_shapes():
	compute('lower-sampling-shapes', expect=values('''
		3 5 0 1 1 2 1 1 3 5 0 7 2 3 3 2 0 5 0 1 6 6 5 5
		1 2 0 2 0 1 1 2 1 2 0 8 1 2 2 1 1 5 0 2 6 6 5 5
		5 1 0 3 2 0 1 3 5 1 0 9 4 5 5 4 2 5 0 3 6 6 5 5
		1 2 0 4 0 1 1 4 1 2 0 10 0 1 1 0 3 5 0 4 6 6 5 5
		5 1 0 5 2 0 1 5 5 1 0 11 4 5 5 4 4 5 0 1 6 6 5 5
		4 6 0 6 2 3 1 6 4 6 0 12 4 5 5 4 5 5 0 2 6 6 5 5
	'''))


@gpu
def sampling_compare():
	compute('lower-sampling-compare', expect=values('''
		56 49 42 35 28 21 14 7 88 88 81 81 74 74 67 67 49 42 35 28 21 14 7 7 136 136 136 136 129 129
		129 129 56 48 41 34 27 20 13 6 56 57 50 43 36 29 22 15 58 59 52 45 38 31 23 15 40 32 25 18
		11 4 5 6 43 529 1037 1553 2061 2612 13 2586 42 529 1036 1544 2060 2612 12 2577 56 561 1066
		1571 28 533 1038 1543 3153 3656 4162 4680 5186 5722 3138 5705 57 570 1075 1580 37 542 1047
		1551 56 49 42 35 28 21 14 7
	'''))


@gpu
def methods():
	compute('build-methods', expect=[6 * i + 2.5 for i in range(16)])


@gpu
def generic_structs():
	compute('build-generic-structs', expect=values('18 6 4.5 13'))


@gpu
def const_if():
	compute('build-const-if', expect=values('10 4 4 9 6 2'))


@gpu
def function_values():
	compute('build-function-values', expect=values('16 16 3 14 12 16 11 9.5 14 40 35 24 10 10'))


@gpu
def value_generics():
	compute('build-value-generics', expect=values('5 3 1 -3 18 6.5 16 14 6 14 32 -12'))


@gpu
def spreads():
	compute('build-spreads', expect=repeat('13.5 114.5 215.5 316.5', 2))


@gpu
def walks():
	compute('build-walks', expect=values('12 3 34 -1 4.5 4 10 112 36 6 26 -1 12 3 104 2'))


@gpu
def keyed():
	compute('build-keyed', expect=values('0.6875 2.125 6 12 7.5 5 5 7 10 34 0 20'))


@gpu
def destructure():
	compute('build-destructure', expect=values('7.5 4 9 7 111 7 6 31 8.5 2 14 11 2 6'))


@gpu
def bits():
	compute('build-bits', expect=values('1540 -23 33 765 69381 13 260 196641 -55 17 50 932'))


@gpu
def const_for():
	compute('build-const-for', expect=values('6 18 4 36 2 11 210 31 6 26 17 18 1 120 20'))


@gpu
def const_fn():
	compute('build-const-fn', expect=values('''
		55 2.25 5.0625 13 2.5 5 32 7 9 1.5 0.27068216 0.036632847 21 21 84
	'''))


@gpu
def const_builtins():
	compute('build-const-builtins', expect=values('''
		32801 32801 21253256 21253256 -691266 -691266 70760 70760 151 151 8 -7 1 489 489 -68922 -68922
		3895961.5 3895961.5
	'''))


@gpu
def bit_reads():
	compute('optbits-reads', expect=values('''
		129 129 28670 28670 -35158 -35158 27245 27245 -49 -49 27 27 36 36 65502 65502 762 762 1680 1680
	'''))


@gpu
def buffer_layouts():
	compute('build-layouts', expect=values('''
		12 16 32 16 128 48 1 4 16 16 8 8 8 8 32 16 16 31 80 55 144 79 208 103 272 127 336 151 400 175
		464 199
	'''))


@gpu
def functions():
	compute('build-functions', expect=values('''
		20 5 20 14 19 12 12 100 11 12 3 18 42 49 39 78 37 76 40 25 28 57 20 43
	'''))


@gpu
def spaces():
	compute('build-spaces', expect=values('2 1004 4 6 3 16 18 7 10 1012 12 22 11 32 26 15'))


@gpu
def inverted_loops():
	compute('optinvert-loops', expect=values('''
		0 0 1 3 3 7 12 18 18 18 18 18 18 18 18 18
		0 0 1 7 2 5 8 16 3 19 6 14 9 9 17 17
		0 0 1 2 13 0 0 1 2 13 0 0 1 2 13 0
		0 2 4 6 8 10 12 14 16 18 99 99 99 99 99 99
		0 1 1 3 6 6 10 15 15 21 28 28 36 45 45 55
		5 5 3 4 5 6 7 8 9 10 11 12 13 14 15 16
	'''))


@gpu
def domain_tables():
	compute('domain-tables', expect=values('''
		112 233 444 1155 266 412 133 244 1455 166 212 433 144 1255 466 112
	'''))


@gpu
def global_constants():
	compute('global-constants', expect=values('''
		5.0625 16.0625 22.0625 16.0625 9.0625 17.0625 12.0625 22.0625
		16.0625 9.0625 13.0625 24.0625 10.0625 16.0625 17.0625 13.0625
	'''))


@gpu
def global_workgroup():
	compute('global-workgroup', expect=range(1, 62, 4))


@gpu
def ranges():
	compute('lower-ranges', expect=values('''
		4112 1048833 2170880 512 3289088 770 212995 1028 4476928 1280 352293 1648 421888 1793 491520
		2048 561152 2818 630787 3076 700544 0 5 0 0 1 0 0 0 2 3 4 0 0 5 0 0 1 0 0 0 2 3 4 0 0 5 0
		0 1 0 0 0 2 3 4 0 0 5 0 0 1 0 0
	'''))


@gpu
def floats():
	compute('lower-floats', expect=values('''
		0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
		160 0 0 0 5 0 0 0 144 0 0 0 128 4 112 0
		99 0 82 0 64 0 0 0 49 0 0 0 32 0 0 0
		16 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
	'''))


@gpu
def split_division():
	compute('optalgebra-split', expect=values('''
		-2 999 2000 3001 4002 1003 1994 2995 3994 2995 3996 4997 3992 4993 5994 4995
		5996 6997 5998 6993 7994 6995 7996 8997 7998 8999 9994 8995 9996 10997 9998 10999
		12000 11001 12002 13003 12004 13005 14006 13001 14002 15003 14004 15005 16006 15007 16002 17003
		16004 17005 18006 17007 18008 19003 18004 19005 20006 19007 20008 21009 20004 21005 22006 21007
	'''))


@gpu
def demotes():
	graphics('lower-demote', 'gl', 'vk')


@gpu
def kills():
	graphics('lower-kill')


@gpu
def remainders():
	compute('lower-rem', expect=values('''
		-4001 -1000 0 -4001 0 0 0 0 -3000.5 -2000 0 -1000.5 -6001 -1000 0 -2001
		-2000 0 0 -3000 -5000.5 -2000 0 -4000.5 -1001 -1000 0 -1 -4000 0 0 -1000
		-0.5 1000 0 3001 4000.5 2000 0 2000.5 1000 0 0 1000 5001 1000 0 1
		2000.5 2000 0 4000.5 6000 0 0 3000 3001 1000 0 2001 0.5 2000 0 1000.5
	'''))


@gpu
def folded_builtins():
	compute('optfold-builtins', 'gl', 'vk', expect=values('''
		2 2 -1 -1 3 3 -2 -2 2 2 4 4 -2 -2 0.75 0.75 0.75 0.75 -1 -1 2 2 -1 -1 -1 -1 2 2 8 8 0 0
		3 3 12 12 -0.75 -0.75 23 23 134 134 15 15 -1 -1 1280 1280 1065353216 1065353216 2 2
		-1073741824 -1073741824 1 1 0 0
	'''))


# Since IR is lowered for every API of a run, the native forms of Direct3D 12 and Vulkan are only
# left in place when each is run alone.
@gpu
def integers():
	for apis in ((), ('vk',), ('dx',)):
		compute('lower-integers', *apis, expect=INTEGERS)


@gpu
def reals():
	for apis in ((), ('dx',)):
		compute('lower-reals', *apis, expect=REALS)


@gpu
def narrow():
	compute('lower-narrow', 'vk', 'dx', expect=NARROW)
	compute('lower-narrow', 'dx', expect=NARROW)
	compute('lower-bytes', 'vk', expect=BYTES)
	compute('lower-narrow', 'vk', '--vk-maintenance9', expect=NARROW)
	compute('lower-bytes', 'vk', '--vk-maintenance9', expect=BYTES)


@gpu
def bitfields():
	compute('lower-bitfields', 'vk', 'dx', expect=BITFIELDS)
	compute('lower-bitfields', 'vk', '--vk-maintenance9', expect=BITFIELDS)


# Bools narrower than 32 bits are stored as bytes and shorts in buffers and run in Vulkan alone.
@gpu
def bools():
	compute('build-bools', 'vk', expect=BOOLS)
	compute('dxil-bools', 'vk', 'dx', expect=DXIL_BOOLS)
	compute('dxil-bools', 'dx', expect=DXIL_BOOLS)
	compute('dxil-memory', 'vk', 'dx', expect=DXIL_MEMORY)
	compute('build-logic', 'vk', 'dx', expect=LOGIC)
	compute('build-logic', 'dx', expect=LOGIC)


@gpu
def columns():
	compute('lower-columns', expect=COLUMNS)
	compute('lower-columns', 'dx', expect=COLUMNS)


# Atomics, barriers, and simdgroup operations in Vulkan. Expected values are right for any simdgroup
# of at least 8 lanes that divides 64.
@gpu('vk')
def vk_atomics():
	compute('atomics', 'vk', expect=ATOMICS)
	compute('atomics-float', 'vk', expect=FLOAT_ATOMICS)
	compute('atomics-int64', 'vk', expect=WIDE_ATOMICS)


@gpu('vk')
def vk_simdgroup():
	compute('simdgroup', 'vk', expect=SIMDGROUP)
	compute('simdgroup-rotate', 'vk', expect=ROTATE)


# The same in OpenGL for GLSL and SPIR-V. Simdgroup rotation is emulated with shuffles. Since SPIR-V
# in OpenGL has no atomics on floats or 64-bit integers, and NVIDIA's GLSL has neither
# GL_EXT_shader_atomic_float nor GL_EXT_shader_explicit_arithmetic_types, both are left out. Because
# NVIDIA's OpenGL driver crashes linking SPIR-V with an OpAtomicLoad of an image texel,
# atomics.bento is run as GLSL alone.
@gpu('gl')
def gl_atomics():
	compute('atomics', 'gl', 'glsl', expect=ATOMICS)


@gpu('gl')
def gl_simdgroup():
	compute('simdgroup', 'gl', expect=SIMDGROUP)
	compute('simdgroup-rotate', 'gl', expect=ROTATE)


# The same in Direct3D 12 through vkd3d-proton. Atomics on floats are left out since DXIL has none.
# Simdgroup operations lowered to other operations and loops for DXIL are run in
# simdgroup-lowered.bento.
@gpu('dx')
def dx_atomics():
	compute('atomics', 'dx', expect=ATOMICS)
	compute('atomics-int64', 'dx', expect=WIDE_ATOMICS)


@gpu('dx')
def dx_simdgroup():
	compute('simdgroup', 'dx', expect=SIMDGROUP)
	compute('simdgroup-rotate', 'dx', expect=ROTATE)
	compute('simdgroup-lowered', 'dx', expect=LOWERED)


# Fuzzing. The cases, std, and images of the compiling cases are the first corpora of every mode.

FUZZ = ROOT / '.build' / 'fuzz'


@once
def seeds():
	sources = FUZZ / 'seeds' / 'source'
	images = FUZZ / 'seeds' / 'ir'
	sources.mkdir(parents=True, exist_ok=True)
	images.mkdir(parents=True, exist_ok=True)
	for case in CASES[:-1] + [ROOT / 'std' / 'std.bento']:
		shutil.copy(case, sources)
	shutil.copy(STD, images)
	compiling = [case for case in CASES if '// error:' not in case.read_text()]
	for case in sorted(compiling, key=lambda case: case.stem not in ('lib', 'shading', 'consts')):
		bto_c('--opt', '-i', images, '-o', images / (case.stem + '.sbc'), case.relative_to(HERE))
	for case in ('test', 'raymarch', 'lib', 'linked'):
		bto_c('-i', images, '-o', images / (case + '.sbc'), source(case))
		skd_opt(images / (case + '.sbc'), '-o', images / (case + '.opt.sbc'))
	skd_link('-o', images / 'program.sbc', images / 'linked.sbc', images / 'lib.sbc', STD)


def fuzz(mode):
	seeds()
	stage = mode.replace('-fail', '')
	corpus = FUZZ / 'corpus' / mode
	corpus.mkdir(parents=True, exist_ok=True)
	flags = ['--' + stage] + (['--fail'] if stage != mode else [])
	os.environ['UBSAN_OPTIONS'] = 'halt_on_error=1:print_stacktrace=1'
	run([FUZZ / 'bin' / ('fuzz' + EXE), *flags, '-max_total_time=%d' % FUZZ_SECONDS,
		'-artifact_prefix=%s/%s-' % (FUZZ, mode), corpus,
		FUZZ / 'seeds' / ('ir' if stage == 'ir' else 'source')])


for mode in ('lex', 'parse', 'sema', 'ir', 'sema-fail', 'ir-fail'):
	register('fuzz', mode, lambda mode=mode: fuzz(mode))


def main():
	global OUT, BIN, STD, WORK, FUZZ_SECONDS
	parser = argparse.ArgumentParser(description='Run the tests of a group.')
	parser.add_argument('group', choices=TESTS)
	parser.add_argument('names', nargs='*', help='tests to run, as names or patterns')
	parser.add_argument('--out', help='the build directory, .build/debug without')
	parser.add_argument('--release', action='store_true', help='use .build/release')
	parser.add_argument('--keep-going', '-k', action='store_true', help='run on after a failure')
	parser.add_argument('--fuzz-seconds', type=int, default=FUZZ_SECONDS)
	args = parser.parse_args()
	os.chdir(HERE)
	if not shutil.which('llvm-dis'):
		extra = [d for d in LLVM_DIRS if os.path.isfile(os.path.join(d, 'llvm-dis'))]
		os.environ['PATH'] = os.pathsep.join([os.environ.get('PATH', ''), *extra])
	OUT = Path(args.out).resolve() if args.out else ROOT / '.build' / (
		'release' if args.release else 'debug')
	BIN = OUT / 'bin'
	STD = OUT / 'std.sbc'
	WORK = OUT / 'test'
	WORK.mkdir(parents=True, exist_ok=True)
	FUZZ_SECONDS = args.fuzz_seconds
	tests = TESTS[args.group]
	if args.names:
		tests = [(name, fn) for name, fn in tests
			if any(fnmatch.fnmatchcase(name, pattern) for pattern in args.names)]
		if not tests:
			sys.exit('no test of %s is named %s' % (args.group, ' or '.join(args.names)))
	passed = failed = 0
	for name, fn in tests:
		try:
			fn()
			passed += 1
			print('ok   %s' % name, flush=True)
		except Failed as error:
			failed += 1
			print('FAIL %s\n  %s' % (name, str(error).replace('\n', '\n  ')), flush=True)
			if not args.keep_going:
				break
	print('%d passed, %d failed' % (passed, failed))
	if MISSING:
		print('checks skipped without %s' % ', '.join(sorted(MISSING)))
	sys.exit(1 if failed else 0)


if __name__ == '__main__':
	main()
