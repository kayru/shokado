#include "skd_host.h"
#include "skd_ir_verify.h"
#include "skd_gen.h"
#include "skd_eval.h"
#include "skd_math.h"

typedef struct Target       Target;
typedef struct FeatureField FeatureField;

struct Target {
	SKDString name;
	SKDString extension; // of the default output, or empty for no output
};

struct FeatureField {
	SKDString feature;
	SKDString field;
	SKDString value;
};

typedef SKDArray(FeatureField, HOST_LIMIT) FeatureFields;

static const Target TARGETS[] = {
	{ SKD_STRING_INIT("glsl"),  SKD_STRING_INIT(".glsl")     },
	{ SKD_STRING_INIT("bto"),   SKD_STRING_INIT(".c")        },
	{ SKD_STRING_INIT("spirv"), SKD_STRING_INIT(".spv")      },
	{ SKD_STRING_INIT("air"),   SKD_STRING_INIT(".metallib") },
	{ SKD_STRING_INIT("dxil"),  SKD_STRING_INIT(".dxil")     },
	{ SKD_STRING_INIT("vm"),    SKD_STRING_INIT(".vm")       },
	{ SKD_STRING_INIT("null"),  SKD_STRING_INIT("")          }
};

static void option_print(SKDString name) {
	skd_stream_print(host_stderr(), SKD_STRING("--"));
	for (SKDLength n = skd_string_length(name), i = 0; i < n; i++) {
		const SKDUint8 c = skd_string_at(name, i);
		skd_stream_print_char(host_stderr(), c == '_' ? '-' : c);
	}
}

static int usage(void) {
	skd_stream_print(host_stderr(), SKD_STRING("usage: skd-llc [options] file.sbc\n"
		"  -o PATH\n"
		"  --target=NAME\n"
		"  --entry=NAME\n"
		"  --feature=NAME.FIELD=VALUE\n"
		"  --opt\n"
		"  --env=NAME\n"
		"  --spirv=1.N\n"
		"  --es\n"
		"  --argument-buffers\n"
		"  --math-flags=FLAGS\n"
		"  --profile=PATH\n"));
#define OPTION_PRINT(name) \
	skd_stream_print(host_stderr(), SKD_STRING("  ")); \
	option_print(SKD_STRING(#name)); \
	skd_stream_print_char(host_stderr(), '\n');
#define SKD(name, ...) OPTION_PRINT(name)
#include "tab/gen_option.inl"
#define SKD(name, ...) OPTION_PRINT(name)
#include "tab/gen_quirk.inl"
#undef OPTION_PRINT
	return 2;
}

static SKDBool option_equal(SKDString arg, SKDString name) {
	const SKDLength n = skd_string_length(name);
	if (skd_string_length(arg) != n + 2 || !skd_string_begins(arg, SKD_STRING("--"))) {
		return false;
	}
	for (SKDLength i = 0; i < n; i++) {
		const SKDUint8 c = skd_string_at(name, i);
		const SKDUint8 spelled = c == '_' ? '-' : c;
		if (skd_string_at(arg, i + 2) != spelled) {
			return false;
		}
	}
	return true;
}

static SKDBool option_parse(SKDGenOptions* options, SKDString arg) {
#define OPTION_PARSE(name) \
	if (option_equal(arg, SKD_STRING(#name))) { \
		options->name = true; \
		return true; \
	}
#define SKD(name, ...) OPTION_PARSE(name)
#include "tab/gen_option.inl"
#define SKD(name, ...) OPTION_PARSE(name)
#include "tab/gen_quirk.inl"
#undef OPTION_PARSE
	return false;
}

static SKDBool option_misplaced(SKDString name, SKDBool vulkan) {
	option_print(name);
	const SKDString tail = vulkan
		? SKD_STRING(" is only for the spirv target\n")
		: SKD_STRING(" is only for the glsl and spirv targets\n");
	skd_stream_print(host_stderr(), tail);
	return true;
}

static SKDBool option_check(const SKDGenOptions* options, SKDBool glsl, SKDBool spirv) {
#define OPTION_CHECK(name, vk) \
	if (options->name && !spirv && (vk || !glsl)) { \
		return option_misplaced(SKD_STRING(#name), vk); \
	}
#define SKD(name, vk, ...) OPTION_CHECK(name, vk)
#include "tab/gen_option.inl"
#define SKD(name, vk, ...) OPTION_CHECK(name, vk)
#include "tab/gen_quirk.inl"
#undef OPTION_CHECK
	return false;
}

static SKDBool field_parse(SKDString text, FeatureField* field) {
	const SKDLength equals = skd_string_index(text, '=');
	const SKDString path = skd_string_slice(text, 0, equals);
	const SKDLength dot = skd_string_index(path, '.');
	field->feature = skd_string_slice(path, 0, dot);
	field->field = skd_string_drop(path, dot + 1);
	field->value = skd_string_drop(text, equals + 1);
	return dot != 0 && skd_string_length(field->field) != 0 && skd_string_length(field->value) != 0;
}

static SKDBool value_parse(const SKDType* type, SKDString text, SKDUint64* lane) {
	const SKDType* const underlying = skd_type_underlying(type);
	const SKDBool real = skd_type_scalar_of(underlying).kind == SKD_SCALAR_KIND_FLOAT;
	const SKDBool negative = skd_string_at(text, 0) == '-';
	const SKDString digits = skd_string_drop(text, negative);
	SKDUint64 magnitude = 0;
	if (type->kind == SKD_TYPE_KIND_ENUM) {
		const SKDString name = skd_string_at(text, 0) == '.' ? skd_string_drop(text, 1) : text;
		const SKDLength n_names = skd_type_name_count(type);
		SKDLength id = 0;
		while (id < n_names && !skd_string_equal(skd_type_name(type, id), name)) {
			id++;
		}
		*lane = id < n_names ? (SKDUint64)skd_slice_addr(type->as.enumeration.enums, id)->value : 0;
		return id < n_names;
	} else if (type->kind == SKD_TYPE_KIND_DOMAIN && real) {
		const SKDBool parsed = skd_const_parse(digits, SKD_CONST_RADIX_ANY, underlying, &magnitude);
		*lane = negative ? magnitude ^ 1ull << SKD_F32_SIGN : magnitude;
		return parsed;
	} else if (type->kind == SKD_TYPE_KIND_DOMAIN) {
		const SKDBool parsed = skd_const_parse_integer(digits, SKD_CONST_RADIX_ANY, &magnitude);
		*lane = negative ? 0 - magnitude : magnitude;
		return parsed;
	}
	*lane = skd_string_equal(text, SKD_STRING("true"));
	return *lane || skd_string_equal(text, SKD_STRING("false"));
}

static SKDDiagnostic location_bare(const void* udata, SKDLocation at) {
	(void)udata;
	(void)at;
	return skd_diagnostic_bare(SKD_STATUS_INVALID);
}

static const FeatureField* field_find(const FeatureFields* fields, SKDString feature,
                                      SKDString name)
{
	for skd_array_each(const FeatureField, field, *fields) {
		if (skd_string_equal(field->feature, feature) && skd_string_equal(field->field, name)) {
			return field;
		}
	}
	return SKD_NULLPTR;
}

static SKDBool feature_repeats(const FeatureFields* fields, SKDLength id) {
	const SKDString feature = skd_array_load(*fields, id).feature;
	for (SKDLength i = 0; i < id; i++) {
		if (skd_string_equal(skd_array_load(*fields, i).feature, feature)) {
			return true;
		}
	}
	return false;
}

static const SKDType* feature_type(SKDIRModule* module, SKDContext* ctx, SKDString name) {
	SKDLength cursor = SKD_TABLE_START;
	SKDUint32 id = 0;
	while (skd_ir_find_symbol(module, ctx, name, SKD_IR_SYMBOL_GLOBAL, &cursor, &id)) {
		const SKDType* const type = skd_slice_load(module->globals, id)->symbol.type;
		if (skd_type_is_feature(type)) {
			return type;
		}
	}
	return SKD_NULLPTR;
}

static SKDBool feature_has(const SKDType* type, SKDString name) {
	for (SKDLength n = skd_slice_length(skd_type_params(type)), i = 0; i < n; i++) {
		if (skd_string_equal(type->as.structure.names[i], name)) {
			return true;
		}
	}
	return false;
}

static SKDStatus payload_encode(SKDContext* ctx, SKDArena* scratch, const FeatureFields* fields,
                                const SKDType* type, SKDIRFeature* feature)
{
	const SKDDiagnostic diag = skd_diagnostic_bare(SKD_STATUS_INVALID);
	const SKDTypes members = skd_type_params(type);
	const SKDLength count = skd_slice_length(members);
	SKDUint8* const bytes = SKD_ALLOC_ARRAY(ctx, &scratch->allocator, SKDUint8, type->size, true);
	SKDUint64* const lanes = SKD_ALLOC_ARRAY(ctx, &scratch->allocator, SKDUint64, count, true);
	SKDLength at = 0;
	if (!bytes || !lanes) {
		return SKD_STATUS_OOM;
	}
	for skd_slice_enumerate(i, members) {
		const SKDType* const member = skd_slice_load(members, i);
		const SKDString name = type->as.structure.names[i];
		const FeatureField* const field = field_find(fields, feature->name, name);
		if (!field) {
			skd_report(ctx, diag, "'{}.{}' is not given", feature->name, name);
			return SKD_STATUS_INVALID;
		} else if (!value_parse(member, field->value, &lanes[i])) {
			skd_report(ctx, diag, "expected a value of '{}' for '{}.{}' but found '{}'", member,
				feature->name, name, field->value);
			return SKD_STATUS_INVALID;
		}
	}
	skd_const_store(type, bytes, lanes, &at);
	feature->payload = skd_agg(SKDBytes){ bytes, type->size };
	return SKD_STATUS_OK;
}

static SKDStatus features_instantiate(SKDContext* ctx, SKDIRModule* module,
                                      const FeatureFields* fields)
{
	const SKDDiagnostic diag = skd_diagnostic_bare(SKD_STATUS_INVALID);
	SKDArena* const scratch = skd_acquire_scratch(ctx);
	const SKDEvalOptions eval = skd_eval_default_options();
	SKDArray(SKDIRFeature, HOST_LIMIT) list;
	SKDIRFeatures features;
	SKDStatus status = SKD_STATUS_INVALID;
	skd_array_init(list);
	for skd_array_each(const FeatureField, field, *fields) {
		const SKDType* const type = feature_type(module, ctx, field->feature);
		if (!type) {
			skd_report(ctx, diag, "undeclared feature '{}'", field->feature);
			goto cleanup;
		} else if (!feature_has(type, field->field)) {
			skd_report(ctx, diag, "'{}' has no field '{}'", field->feature, field->field);
			goto cleanup;
		} else if (field_find(fields, field->feature, field->field) != field) {
			skd_report(ctx, diag, "'{}.{}' already supplied a value", field->feature, field->field);
			goto cleanup;
		}
	}
	for skd_array_enumerate(i, *fields) {
		SKDIRFeature feature = { skd_array_load(*fields, i).feature, { SKD_NULLPTR, 0 } };
		if (feature_repeats(fields, i)) {
			continue;
		}
		const SKDType* const type = feature_type(module, ctx, feature.name);
		status = payload_encode(ctx, scratch, fields, type, &feature);
		if (status != SKD_STATUS_OK) {
			goto cleanup;
		}
		skd_array_push(list, feature);
	}
	features = skd_agg(SKDIRFeatures){ skd_array_begin(list), skd_array_length(list) };
	status = skd_ir_instantiate(module, features, &eval, ctx, location_bare, SKD_NULLPTR);
cleanup:
	skd_release_scratch(ctx, scratch);
	return status;
}

static const Target* target_find(SKDString name) {
	for (SKDLength n = SKD_COUNTOF(TARGETS), i = 0; i < n; i++) {
		if (skd_string_fold_equal(TARGETS[i].name, name)) {
			return &TARGETS[i];
		}
	}
	return SKD_NULLPTR;
}

int main(int argc, char** argv) {
	Host host;
	SKDString path = skd_string_make(SKD_NULLPTR, 0);
	SKDString output = path;
	SKDString derived = path;
	SKDGenOptions options = skd_gen_default_options();
	const Target* target = &TARGETS[0];
	FeatureFields fields;
	skd_array_init(fields);
	host_init(&host);
	for (int i = 1; i < argc; i++) {
		const SKDString arg = host_string(argv[i]);
		const SKDString value = skd_string_drop(arg, skd_string_index(arg, '=') + 1);
		const SKDUint8 minor = skd_string_at(arg, 10);
		if (skd_string_equal(arg, SKD_STRING("-o")) && i + 1 < argc && !skd_slice_data(output)) {
			output = host_string(argv[++i]);
		} else if (skd_string_begins(arg, SKD_STRING("--target="))) {
			if (!(target = target_find(value))) {
				skd_fmt(host_stderr(), "{}: no such target\n", value);
				return 2;
			}
		} else if (skd_string_begins(arg, SKD_STRING("--entry="))) {
			options.entry = value;
		} else if (skd_string_begins(arg, SKD_STRING("--feature="))) {
			FeatureField field;
			if (skd_array_length(fields) == HOST_LIMIT || !field_parse(value, &field)) {
				return usage();
			}
			skd_array_push(fields, field);
		} else if (skd_string_equal(arg, SKD_STRING("--opt"))) {
			options.opt = SKD_OPT_ALL;
		} else if (skd_string_equal(arg, SKD_STRING("--es"))) {
			options.es = true;
		} else if (skd_string_equal(arg, SKD_STRING("--argument-buffers"))) {
			options.argument_buffers = true;
		} else if (skd_string_begins(arg, SKD_STRING("--math-flags="))) {
			if (!host_parse_math(value, &options.math_flags)) {
				return usage();
			}
			options.math_override = true;
		} else if (option_parse(&options, arg)) {
			continue;
		} else if (skd_string_begins(arg, SKD_STRING("--env="))) {
			options.environment = value;
		} else if (skd_string_begins(arg, SKD_STRING("--spirv=1.")) && skd_string_length(arg) == 11
		        && minor >= '0' && minor <= '6')
		{
			options.version = 100 + (SKDUint32)(minor - '0') * 10;
		} else if (host_parse_profile(&host, arg)) {
			continue;
		} else if ((skd_string_at(arg, 0) == '-' && skd_string_length(arg) > 1)
		        || skd_slice_data(path))
		{
			return usage();
		} else {
			path = arg;
		}
	}
	const SKDBool spirv = skd_string_equal(target->name, SKD_STRING("spirv"));
	const SKDBool air = skd_string_equal(target->name, SKD_STRING("air"));
	const SKDBool glsl = skd_string_equal(target->name, SKD_STRING("glsl"));
	if (!skd_slice_data(path)) {
		return usage();
	} else if (!spirv && options.version != 0) {
		skd_stream_print(host_stderr(), SKD_STRING("--spirv is only for the spirv target\n"));
		return 2;
	} else if (!spirv && !air && skd_string_length(options.environment) != 0) {
		skd_stream_print(host_stderr(), SKD_STRING("--env is only for the spirv and air targets\n"));
		return 2;
	} else if (options.es && !glsl) {
		skd_stream_print(host_stderr(), SKD_STRING("--es is only for the glsl target\n"));
		return 2;
	} else if (options.argument_buffers && !air) {
		skd_stream_print(host_stderr(), SKD_STRING("--argument-buffers is only for the air target\n"));
		return 2;
	} else if (option_check(&options, glsl, spirv)) {
		return 2;
	}
	// Targets with nothing to write need no file unless one is given explicitly.
	if (!skd_slice_data(output) && skd_string_length(target->extension) != 0) {
		if (!host_alloc_output_name(path, SKD_STRING(".sbc"), target->extension, &derived)) {
			skd_raise(&host.context, SKD_STATUS_OOM);
			return 1;
		}
		output = derived;
	}
	SKDIRModule module;
	SKDBufferStream code;
	SKDString bytes;
	HostOutput out;
	SKDStatus status = bytecode_read(&host, path, &module);
	if (status == SKD_STATUS_OK) {
		status = skd_ir_verify(&module, &host.context);
	}
	if (status == SKD_STATUS_OK && skd_array_length(fields) != 0) {
		status = features_instantiate(&host.context, &module, &fields);
	}
	// Code is generated before the output is opened. Nothing that looks like a real output is left
	// behind on failure.
	skd_buffer_stream_init(&code, SKD_NULLPTR, &host.heap);
	if (status == SKD_STATUS_OK) {
		status = skd_gen(target->name, &module, &options, &code.stream, &host.context);
	}
	if (status == SKD_STATUS_OK) {
		status = skd_buffer_stream_result(&code, &bytes);
	}
	if (status == SKD_STATUS_OK && skd_slice_data(output)
	 && (status = host_open(&host, output, &out)) == SKD_STATUS_OK)
	{
		skd_stream_write(out.stream, skd_slice_data(bytes), skd_string_length(bytes));
		status = host_close(&host, output, &out);
	}
	skd_buffer_stream_fini(&code);
	skd_ir_module_fini(&module);
	host_free_output_name(derived);
	host_fini(&host);
	return status == SKD_STATUS_OK ? 0 : 1;
}
