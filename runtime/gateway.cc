// Gateway of a generated FMU: variables, dynamic protobuf messages and gRPC calls (see gateway.h).
//
// resources/config.json (written by the generator, read as a google.protobuf.Struct):
//   instantiationToken, descriptorSet (base64 FileDescriptorSet),
//   parameters {target, deadline, tls} (value references),
//   variables [{vr, type, causality, size, start}],
//   methods [{name, path, input, output, requestClock, responseClock, status, message, responses, pending,
//             asynchronous, request [binding], response [binding]}]
//   binding: {vr, path [field names], count (vr of the count of the array, request only), isCount, capacity}

#include "gateway.h"

#include <absl/strings/escaping.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/descriptor_database.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/struct.pb.h>
#include <google/protobuf/util/json_util.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gpb = google::protobuf;

namespace {

struct Binding {
    uint32_t vr = 0;
    std::vector<const gpb::FieldDescriptor *> path;
    int repeated = -1;      // index in path of the repeated field, -1: none
    uint32_t count_vr = 0;  // request: variable giving the number of elements to send, 0: none
    bool is_count = false;  // response: variable receiving the number of elements of the repeated field ending path
    size_t capacity = 1;    // number of elements of the variable (of the arrays counted, for is_count)
};

struct Arrival {
    grpc::Status status;
    std::string payload;
};

struct Call {
    grpc::ClientContext context;
    grpc::ByteBuffer request;
    grpc::ByteBuffer response;
    bool done = false;  // synchronous calls; guarded by gw::mutex
    grpc::Status status;
};

struct Method {
    std::string name;
    std::string path;  // "/package.Service/Method"
    const gpb::Descriptor *input = nullptr;
    const gpb::Descriptor *output = nullptr;
    uint32_t request_clock = 0, response_clock = 0;
    uint32_t status_vr = 0, message_vr = 0, responses_vr = 0, pending_vr = 0, asynchronous_vr = 0;
    std::vector<Binding> request, response;
    std::deque<Arrival> arrived;  // asynchronous responses not delivered yet; guarded by gw::mutex
    uint32_t pending = 0;         // requests sent and not delivered yet (FMI thread)
};

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string format(const char *fmt, va_list args) {
    char buffer[2048];
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    return buffer;
}

[[noreturn]] void fail(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::string message = format(fmt, args);
    va_end(args);
    throw Error(message);
}

}  // namespace

struct gw {
    gw_log_t log = nullptr;
    void *log_env = nullptr;

    std::vector<gw_variable_t> variables;  // index: value reference; 0 (time) unused
    std::vector<bool> defined;
    uint32_t target_vr = 0, deadline_vr = 0, tls_vr = 0;

    // Order matters: the pool uses the database, the factory and the methods use the pool.
    gpb::SimpleDescriptorDatabase database;
    std::unique_ptr<gpb::DescriptorPool> pool;
    std::unique_ptr<gpb::DynamicMessageFactory> factory;
    std::vector<std::unique_ptr<Method>> methods;

    std::shared_ptr<grpc::Channel> channel;
    std::unique_ptr<grpc::GenericStub> stub;

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::shared_ptr<Call>> calls;  // in flight; guarded by mutex

    void logf(int status, const char *fmt, ...) {
        if (!log) return;
        va_list args;
        va_start(args, fmt);
        std::string message = format(fmt, args);
        va_end(args);
        log(log_env, status, message.c_str());
    }

    gw_variable_t &var(uint32_t vr) {
        if (vr >= variables.size() || !defined[vr]) fail("unknown value reference %u", vr);
        return variables[vr];
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// Variables
// ---------------------------------------------------------------------------------------------------------------------

static void allocate(gw_variable_t &v) {
    size_t n = v.size;
    switch (v.type) {
        case GW_FLOAT32: v.v.f32 = static_cast<float *>(calloc(n, sizeof(float))); break;
        case GW_FLOAT64: v.v.f64 = static_cast<double *>(calloc(n, sizeof(double))); break;
        case GW_INT32: v.v.i32 = static_cast<int32_t *>(calloc(n, sizeof(int32_t))); break;
        case GW_INT64:
        case GW_ENUMERATION: v.v.i64 = static_cast<int64_t *>(calloc(n, sizeof(int64_t))); break;
        case GW_UINT32: v.v.u32 = static_cast<uint32_t *>(calloc(n, sizeof(uint32_t))); break;
        case GW_UINT64: v.v.u64 = static_cast<uint64_t *>(calloc(n, sizeof(uint64_t))); break;
        case GW_BOOLEAN:
        case GW_CLOCK: v.v.b = static_cast<bool *>(calloc(n, sizeof(bool))); break;
        case GW_STRING:
            v.v.s = static_cast<char **>(calloc(n, sizeof(char *)));
            for (size_t i = 0; i < n; i++) v.v.s[i] = strdup("");
            break;
        case GW_BINARY:
            v.bin = static_cast<uint8_t **>(calloc(n, sizeof(uint8_t *)));
            v.bin_size = static_cast<size_t *>(calloc(n, sizeof(size_t)));
            break;
    }
}

static void release(gw_variable_t &v) {
    if (v.type == GW_STRING && v.v.s) {
        for (size_t i = 0; i < v.size; i++) free(v.v.s[i]);
    }
    if (v.type == GW_BINARY) {
        for (size_t i = 0; i < v.size; i++) free(v.bin[i]);
        free(v.bin);
        free(v.bin_size);
    } else {
        free(v.v.f64);  // any member of the union
    }
}

extern "C" void gw_set_string(gw_variable_t *var, size_t index, const char *value) {
    free(var->v.s[index]);
    var->v.s[index] = strdup(value ? value : "");
}

extern "C" void gw_set_binary(gw_variable_t *var, size_t index, const uint8_t *value, size_t size) {
    free(var->bin[index]);
    var->bin[index] = nullptr;
    var->bin_size[index] = size;
    if (size) {
        var->bin[index] = static_cast<uint8_t *>(malloc(size));
        memcpy(var->bin[index], value, size);
    }
}

// Default value of an element (array elements beyond the count of a response).
static void clear_element(gw_variable_t &v, size_t i) {
    switch (v.type) {
        case GW_FLOAT32: v.v.f32[i] = 0; break;
        case GW_FLOAT64: v.v.f64[i] = 0; break;
        case GW_INT32: v.v.i32[i] = 0; break;
        case GW_INT64:
        case GW_ENUMERATION: v.v.i64[i] = 0; break;
        case GW_UINT32: v.v.u32[i] = 0; break;
        case GW_UINT64: v.v.u64[i] = 0; break;
        case GW_BOOLEAN:
        case GW_CLOCK: v.v.b[i] = false; break;
        case GW_STRING: gw_set_string(&v, i, ""); break;
        case GW_BINARY: gw_set_binary(&v, i, nullptr, 0); break;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------------------------------------------------

static const gpb::Value &member(const gpb::Struct &s, const char *key) {
    auto it = s.fields().find(key);
    if (it == s.fields().end()) fail("config.json: missing \"%s\"", key);
    return it->second;
}

static bool has_member(const gpb::Struct &s, const char *key) { return s.fields().count(key) != 0; }

static double number(const gpb::Value &v) {
    if (v.has_number_value()) return v.number_value();
    if (v.has_bool_value()) return v.bool_value();
    if (v.has_string_value()) return strtod(v.string_value().c_str(), nullptr);
    fail("config.json: number expected");
}

static uint32_t vr_of(const gpb::Struct &s, const char *key) { return static_cast<uint32_t>(number(member(s, key))); }

static const std::string &text(const gpb::Value &v) {
    if (!v.has_string_value()) fail("config.json: string expected");
    return v.string_value();
}

static const gpb::ListValue &list(const gpb::Value &v) {
    if (!v.has_list_value()) fail("config.json: list expected");
    return v.list_value();
}

static const gpb::Struct &object(const gpb::Value &v) {
    if (!v.has_struct_value()) fail("config.json: object expected");
    return v.struct_value();
}

static gw_type_t type_of(const std::string &name) {
    static const struct {
        const char *name;
        gw_type_t type;
    } types[] = {{"Float32", GW_FLOAT32}, {"Float64", GW_FLOAT64},     {"Int32", GW_INT32},     {"Int64", GW_INT64},
                 {"UInt32", GW_UINT32},   {"UInt64", GW_UINT64},       {"Boolean", GW_BOOLEAN}, {"String", GW_STRING},
                 {"Binary", GW_BINARY},   {"Enumeration", GW_ENUMERATION}, {"Clock", GW_CLOCK}};
    for (const auto &t : types)
        if (name == t.name) return t.type;
    fail("config.json: unknown type \"%s\"", name.c_str());
}

// Start value of an element. 64-bit integers may be given as strings (exact), binaries as hexadecimal strings.
static void set_start(gw_variable_t &v, size_t i, const gpb::Value &value) {
    switch (v.type) {
        case GW_FLOAT32: v.v.f32[i] = static_cast<float>(number(value)); break;
        case GW_FLOAT64: v.v.f64[i] = number(value); break;
        case GW_INT32: v.v.i32[i] = static_cast<int32_t>(number(value)); break;
        case GW_UINT32: v.v.u32[i] = static_cast<uint32_t>(number(value)); break;
        case GW_INT64:
        case GW_ENUMERATION:
            v.v.i64[i] = value.has_string_value() ? strtoll(value.string_value().c_str(), nullptr, 10)
                                                  : static_cast<int64_t>(number(value));
            break;
        case GW_UINT64:
            v.v.u64[i] = value.has_string_value() ? strtoull(value.string_value().c_str(), nullptr, 10)
                                                  : static_cast<uint64_t>(number(value));
            break;
        case GW_BOOLEAN:
        case GW_CLOCK: v.v.b[i] = value.has_bool_value() ? value.bool_value() : number(value) != 0; break;
        case GW_STRING: gw_set_string(&v, i, text(value).c_str()); break;
        case GW_BINARY: {
            std::string bytes;
            if (!absl::HexStringToBytes(text(value), &bytes)) fail("config.json: bad hexadecimal start value");
            gw_set_binary(&v, i, reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
            break;
        }
    }
}

// Type of variable expected for a field.
static bool compatible(const gpb::FieldDescriptor *field, gw_type_t type) {
    switch (field->cpp_type()) {
        case gpb::FieldDescriptor::CPPTYPE_DOUBLE: return type == GW_FLOAT64;
        case gpb::FieldDescriptor::CPPTYPE_FLOAT: return type == GW_FLOAT32;
        case gpb::FieldDescriptor::CPPTYPE_INT32: return type == GW_INT32;
        case gpb::FieldDescriptor::CPPTYPE_INT64: return type == GW_INT64;
        case gpb::FieldDescriptor::CPPTYPE_UINT32: return type == GW_UINT32;
        case gpb::FieldDescriptor::CPPTYPE_UINT64: return type == GW_UINT64;
        case gpb::FieldDescriptor::CPPTYPE_BOOL: return type == GW_BOOLEAN;
        case gpb::FieldDescriptor::CPPTYPE_ENUM: return type == GW_ENUMERATION;
        case gpb::FieldDescriptor::CPPTYPE_STRING:
            return field->type() == gpb::FieldDescriptor::TYPE_BYTES ? type == GW_BINARY : type == GW_STRING;
        case gpb::FieldDescriptor::CPPTYPE_MESSAGE: return false;
    }
    return false;
}

static Binding make_binding(gw *g, const gpb::Descriptor *root, const gpb::Struct &config, bool request) {
    Binding b;
    b.vr = vr_of(config, "vr");
    b.is_count = has_member(config, "isCount") && member(config, "isCount").bool_value();
    if (has_member(config, "count")) b.count_vr = vr_of(config, "count");
    const gw_variable_t &v = g->var(b.vr);
    b.capacity = b.is_count ? static_cast<size_t>(number(member(config, "capacity"))) : v.size;

    const gpb::Descriptor *message = root;
    const auto &names = list(member(config, "path")).values();
    for (int i = 0; i < names.size(); i++) {
        if (!message) fail("config.json: path of variable %u goes through a scalar field", b.vr);
        const std::string &name = text(names[i]);
        const gpb::FieldDescriptor *field = message->FindFieldByName(name);
        if (!field) fail("config.json: no field \"%s\" in %s", name.c_str(), std::string(message->full_name()).c_str());
        if (field->is_repeated()) {
            if (b.repeated >= 0) fail("config.json: variable %u: repeated field inside a repeated field", b.vr);
            b.repeated = i;
        }
        b.path.push_back(field);
        message = field->message_type();
    }
    if (b.path.empty()) fail("config.json: empty path for variable %u", b.vr);
    const gpb::FieldDescriptor *leaf = b.path.back();
    if (b.is_count) {
        if (!leaf->is_repeated() || v.type != GW_UINT32) fail("config.json: bad count variable %u", b.vr);
    } else {
        if (!compatible(leaf, v.type))
            fail("config.json: variable %u does not match the type of field %s", b.vr,
                 std::string(leaf->full_name()).c_str());
        if ((b.repeated >= 0) != (v.size > 1 || b.count_vr != 0) && request)
            fail("config.json: variable %u: array without count or count without array", b.vr);
    }
    return b;
}

static void load(gw *g, const std::string &resources, const char *token) {
    std::string filename = resources + "/config.json";
    std::ifstream file(filename, std::ios::binary);
    if (!file) fail("cannot read %s", filename.c_str());
    std::stringstream content;
    content << file.rdbuf();

    gpb::Struct root;
    auto status = gpb::util::JsonStringToMessage(content.str(), &root);
    if (!status.ok()) fail("%s: %s", filename.c_str(), std::string(status.message()).c_str());

    if (token && text(member(root, "instantiationToken")) != token)
        fail("instantiation token \"%s\" does not match the FMU", token);

    // Descriptors of the services and messages.
    std::string bytes;
    if (!absl::Base64Unescape(text(member(root, "descriptorSet")), &bytes)) fail("config.json: bad descriptorSet");
    gpb::FileDescriptorSet set;
    if (!set.ParseFromString(bytes)) fail("config.json: bad descriptorSet");
    for (const auto &file_proto : set.file()) g->database.Add(file_proto);
    g->pool = std::make_unique<gpb::DescriptorPool>(&g->database);
    g->factory = std::make_unique<gpb::DynamicMessageFactory>(g->pool.get());

    // Variables.
    for (const auto &item : list(member(root, "variables")).values()) {
        const gpb::Struct &config = object(item);
        uint32_t vr = vr_of(config, "vr");
        if (vr == 0) fail("config.json: value reference 0 is reserved for time");
        if (vr >= g->variables.size()) {
            g->variables.resize(vr + 1, gw_variable_t{});
            g->defined.resize(vr + 1, false);
        }
        if (g->defined[vr]) fail("config.json: value reference %u defined twice", vr);
        gw_variable_t &v = g->variables[vr];
        v.type = type_of(text(member(config, "type")));
        const std::string &causality = text(member(config, "causality"));
        v.causality = causality == "input" ? GW_INPUT : causality == "output" ? GW_OUTPUT : GW_PARAMETER;
        v.size = has_member(config, "size") ? static_cast<size_t>(number(member(config, "size"))) : 1;
        if (v.size == 0) fail("config.json: variable %u has no element", vr);
        allocate(v);
        g->defined[vr] = true;
        if (has_member(config, "start")) {
            const gpb::Value &start = member(config, "start");
            if (start.has_list_value()) {
                const auto &values = start.list_value().values();
                for (size_t i = 0; i < v.size && i < static_cast<size_t>(values.size()); i++) set_start(v, i, values[i]);
            } else {
                for (size_t i = 0; i < v.size; i++) set_start(v, i, start);
            }
        }
    }

    const gpb::Struct &parameters = object(member(root, "parameters"));
    g->target_vr = vr_of(parameters, "target");
    g->deadline_vr = vr_of(parameters, "deadline");
    g->tls_vr = vr_of(parameters, "tls");
    if (g->var(g->target_vr).type != GW_STRING || g->var(g->deadline_vr).type != GW_FLOAT64 ||
        g->var(g->tls_vr).type != GW_BOOLEAN)
        fail("config.json: bad types of the parameters");

    // Methods.
    for (const auto &item : list(member(root, "methods")).values()) {
        const gpb::Struct &config = object(item);
        auto m = std::make_unique<Method>();
        m->name = text(member(config, "name"));
        m->path = text(member(config, "path"));
        m->input = g->pool->FindMessageTypeByName(text(member(config, "input")));
        m->output = g->pool->FindMessageTypeByName(text(member(config, "output")));
        if (!m->input || !m->output) fail("config.json: messages of %s not found", m->name.c_str());
        m->request_clock = vr_of(config, "requestClock");
        m->response_clock = vr_of(config, "responseClock");
        m->status_vr = vr_of(config, "status");
        m->message_vr = vr_of(config, "message");
        m->responses_vr = vr_of(config, "responses");
        m->pending_vr = vr_of(config, "pending");
        m->asynchronous_vr = vr_of(config, "asynchronous");
        if (g->var(m->request_clock).type != GW_CLOCK || g->var(m->response_clock).type != GW_CLOCK ||
            g->var(m->status_vr).type != GW_INT32 || g->var(m->message_vr).type != GW_STRING ||
            g->var(m->responses_vr).type != GW_UINT64 || g->var(m->pending_vr).type != GW_UINT32 ||
            g->var(m->asynchronous_vr).type != GW_BOOLEAN)
            fail("config.json: bad types of the variables of %s", m->name.c_str());
        for (const auto &b : list(member(config, "request")).values())
            m->request.push_back(make_binding(g, m->input, object(b), true));
        for (const auto &b : list(member(config, "response")).values())
            m->response.push_back(make_binding(g, m->output, object(b), false));
        g->methods.push_back(std::move(m));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------------------------------------------------

// True if element i of the variable equals the default value of the (singular) field.
static bool is_default(const gw_variable_t &v, size_t i, const gpb::FieldDescriptor *f) {
    switch (f->cpp_type()) {
        case gpb::FieldDescriptor::CPPTYPE_DOUBLE: return v.v.f64[i] == f->default_value_double();
        case gpb::FieldDescriptor::CPPTYPE_FLOAT: return v.v.f32[i] == f->default_value_float();
        case gpb::FieldDescriptor::CPPTYPE_INT32: return v.v.i32[i] == f->default_value_int32();
        case gpb::FieldDescriptor::CPPTYPE_INT64: return v.v.i64[i] == f->default_value_int64();
        case gpb::FieldDescriptor::CPPTYPE_UINT32: return v.v.u32[i] == f->default_value_uint32();
        case gpb::FieldDescriptor::CPPTYPE_UINT64: return v.v.u64[i] == f->default_value_uint64();
        case gpb::FieldDescriptor::CPPTYPE_BOOL: return v.v.b[i] == f->default_value_bool();
        case gpb::FieldDescriptor::CPPTYPE_ENUM: return v.v.i64[i] == f->default_value_enum()->number();
        case gpb::FieldDescriptor::CPPTYPE_STRING:
            if (v.type == GW_BINARY)
                return std::string(reinterpret_cast<const char *>(v.bin[i]), v.bin_size[i]) == f->default_value_string();
            return f->default_value_string() == v.v.s[i];
        default: return true;
    }
}

static std::string binary(const gw_variable_t &v, size_t i) {
    return v.bin_size[i] ? std::string(reinterpret_cast<const char *>(v.bin[i]), v.bin_size[i]) : std::string();
}

static void set_field(gpb::Message *m, const gpb::FieldDescriptor *f, const gw_variable_t &v, size_t i) {
    const gpb::Reflection *r = m->GetReflection();
    switch (f->cpp_type()) {
        case gpb::FieldDescriptor::CPPTYPE_DOUBLE: r->SetDouble(m, f, v.v.f64[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_FLOAT: r->SetFloat(m, f, v.v.f32[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_INT32: r->SetInt32(m, f, v.v.i32[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_INT64: r->SetInt64(m, f, v.v.i64[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_UINT32: r->SetUInt32(m, f, v.v.u32[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_UINT64: r->SetUInt64(m, f, v.v.u64[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_BOOL: r->SetBool(m, f, v.v.b[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_ENUM: r->SetEnumValue(m, f, static_cast<int>(v.v.i64[i])); break;
        case gpb::FieldDescriptor::CPPTYPE_STRING:
            r->SetString(m, f, v.type == GW_BINARY ? binary(v, i) : std::string(v.v.s[i]));
            break;
        default: break;
    }
}

static void add_field(gpb::Message *m, const gpb::FieldDescriptor *f, const gw_variable_t &v, size_t i) {
    const gpb::Reflection *r = m->GetReflection();
    switch (f->cpp_type()) {
        case gpb::FieldDescriptor::CPPTYPE_DOUBLE: r->AddDouble(m, f, v.v.f64[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_FLOAT: r->AddFloat(m, f, v.v.f32[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_INT32: r->AddInt32(m, f, v.v.i32[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_INT64: r->AddInt64(m, f, v.v.i64[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_UINT32: r->AddUInt32(m, f, v.v.u32[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_UINT64: r->AddUInt64(m, f, v.v.u64[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_BOOL: r->AddBool(m, f, v.v.b[i]); break;
        case gpb::FieldDescriptor::CPPTYPE_ENUM: r->AddEnumValue(m, f, static_cast<int>(v.v.i64[i])); break;
        case gpb::FieldDescriptor::CPPTYPE_STRING:
            r->AddString(m, f, v.type == GW_BINARY ? binary(v, i) : std::string(v.v.s[i]));
            break;
        default: break;
    }
}

// Element i of the variable from field f of m: singular field if index < 0, else element `index` of the repeated field.
static void get_field(const gpb::Message &m, const gpb::FieldDescriptor *f, int index, gw_variable_t &v, size_t i) {
    const gpb::Reflection *r = m.GetReflection();
    bool rep = index >= 0;
    switch (f->cpp_type()) {
        case gpb::FieldDescriptor::CPPTYPE_DOUBLE:
            v.v.f64[i] = rep ? r->GetRepeatedDouble(m, f, index) : r->GetDouble(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_FLOAT:
            v.v.f32[i] = rep ? r->GetRepeatedFloat(m, f, index) : r->GetFloat(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_INT32:
            v.v.i32[i] = rep ? r->GetRepeatedInt32(m, f, index) : r->GetInt32(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_INT64:
            v.v.i64[i] = rep ? r->GetRepeatedInt64(m, f, index) : r->GetInt64(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_UINT32:
            v.v.u32[i] = rep ? r->GetRepeatedUInt32(m, f, index) : r->GetUInt32(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_UINT64:
            v.v.u64[i] = rep ? r->GetRepeatedUInt64(m, f, index) : r->GetUInt64(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_BOOL: v.v.b[i] = rep ? r->GetRepeatedBool(m, f, index) : r->GetBool(m, f); break;
        case gpb::FieldDescriptor::CPPTYPE_ENUM:
            v.v.i64[i] = rep ? r->GetRepeatedEnumValue(m, f, index) : r->GetEnumValue(m, f);
            break;
        case gpb::FieldDescriptor::CPPTYPE_STRING: {
            std::string s = rep ? r->GetRepeatedString(m, f, index) : r->GetString(m, f);
            if (v.type == GW_BINARY)
                gw_set_binary(&v, i, reinterpret_cast<const uint8_t *>(s.data()), s.size());
            else
                gw_set_string(&v, i, s.c_str());
            break;
        }
        default: break;
    }
}

// Message reached through the singular message fields path[from, to) of m (created when missing).
static gpb::Message *mutable_path(gw *g, gpb::Message *m, const Binding &b, size_t from, size_t to) {
    for (size_t i = from; i < to; i++) m = m->GetReflection()->MutableMessage(m, b.path[i], g->factory.get());
    return m;
}

static const gpb::Message *const_path(gw *g, const gpb::Message *m, const Binding &b, size_t from, size_t to) {
    for (size_t i = from; i < to; i++) m = &m->GetReflection()->GetMessage(*m, b.path[i], g->factory.get());
    return m;
}

// Request from the current values of the request fields. A singular field is set only if its value differs from its
// default (no side effect on the presence of messages and oneofs); an array sends `count` elements.
static std::unique_ptr<gpb::Message> build_request(gw *g, Method &method) {
    std::unique_ptr<gpb::Message> request(g->factory->GetPrototype(method.input)->New());
    for (const Binding &b : method.request) {
        const gw_variable_t &v = g->var(b.vr);
        size_t last = b.path.size() - 1;
        if (b.repeated < 0) {
            if (is_default(v, 0, b.path[last])) continue;
            set_field(mutable_path(g, request.get(), b, 0, last), b.path[last], v, 0);
            continue;
        }
        size_t count = b.count_vr ? std::min<size_t>(g->var(b.count_vr).v.u32[0], v.size) : v.size;
        if (count == 0) continue;
        size_t r = static_cast<size_t>(b.repeated);
        gpb::Message *parent = mutable_path(g, request.get(), b, 0, r);
        const gpb::FieldDescriptor *field = b.path[r];
        if (r == last) {
            for (size_t i = 0; i < count; i++) add_field(parent, field, v, i);
            continue;
        }
        // Repeated message: the sub-fields of the elements share the count; the first variable adds the elements.
        const gpb::Reflection *reflection = parent->GetReflection();
        while (static_cast<size_t>(reflection->FieldSize(*parent, field)) < count)
            reflection->AddMessage(parent, field, g->factory.get());
        for (size_t i = 0; i < count; i++) {
            gpb::Message *element = reflection->MutableRepeatedMessage(parent, field, static_cast<int>(i));
            set_field(mutable_path(g, element, b, r + 1, last), b.path[last], v, i);
        }
    }
    return request;
}

static void apply_response(gw *g, Method &method, const gpb::Message &response) {
    for (const Binding &b : method.response) {
        gw_variable_t &v = g->var(b.vr);
        size_t last = b.path.size() - 1;
        if (b.is_count) {
            const gpb::Message *parent = const_path(g, &response, b, 0, last);
            size_t size = static_cast<size_t>(parent->GetReflection()->FieldSize(*parent, b.path[last]));
            v.v.u32[0] = static_cast<uint32_t>(std::min(size, b.capacity));
            continue;
        }
        if (b.repeated < 0) {
            get_field(*const_path(g, &response, b, 0, last), b.path[last], -1, v, 0);
            continue;
        }
        size_t r = static_cast<size_t>(b.repeated);
        const gpb::Message *parent = const_path(g, &response, b, 0, r);
        const gpb::FieldDescriptor *field = b.path[r];
        const gpb::Reflection *reflection = parent->GetReflection();
        size_t count = std::min(static_cast<size_t>(reflection->FieldSize(*parent, field)), v.size);
        for (size_t i = 0; i < count; i++) {
            if (r == last) {
                get_field(*parent, field, static_cast<int>(i), v, i);
            } else {
                const gpb::Message &element = reflection->GetRepeatedMessage(*parent, field, static_cast<int>(i));
                get_field(*const_path(g, &element, b, r + 1, last), b.path[last], -1, v, i);
            }
        }
        for (size_t i = count; i < v.size; i++) clear_element(v, i);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------------------------------------------------

static std::string dump(const grpc::ByteBuffer &buffer) {
    std::vector<grpc::Slice> slices;
    std::string bytes;
    if (buffer.Dump(&slices).ok())
        for (const auto &slice : slices) bytes.append(reinterpret_cast<const char *>(slice.begin()), slice.size());
    return bytes;
}

// A response (or an error) becomes the outputs of the method; the response clock ticks.
static void deliver(gw *g, Method &method, grpc::Status status, const std::string &payload) {
    if (status.ok()) {
        std::unique_ptr<gpb::Message> response(g->factory->GetPrototype(method.output)->New());
        if (response->ParseFromString(payload))
            apply_response(g, method, *response);
        else
            status = grpc::Status(grpc::StatusCode::INTERNAL, "cannot parse the response");
    }
    if (!status.ok())
        g->logf(1, "%s: %s (status %d)", method.name.c_str(), status.error_message().c_str(),
                static_cast<int>(status.error_code()));
    g->var(method.status_vr).v.i32[0] = static_cast<int32_t>(status.error_code());
    gw_set_string(&g->var(method.message_vr), 0, status.error_message().c_str());
    g->var(method.responses_vr).v.u64[0] += 1;
    if (method.pending) method.pending -= 1;
    g->var(method.pending_vr).v.u32[0] = method.pending;
    g->var(method.response_clock).v.b[0] = true;
}

static void forget(gw *g, const std::shared_ptr<Call> &call) {
    auto it = std::find(g->calls.begin(), g->calls.end(), call);
    if (it != g->calls.end()) g->calls.erase(it);
}

// ---------------------------------------------------------------------------------------------------------------------
// C interface
// ---------------------------------------------------------------------------------------------------------------------

extern "C" gw_t *gw_create(const char *resources, const char *token, gw_log_t log, void *log_env) {
    auto g = std::make_unique<gw>();
    g->log = log;
    g->log_env = log_env;
    try {
        load(g.get(), resources, token);
    } catch (const std::exception &e) {
        g->logf(3, "%s", e.what());
        for (size_t vr = 0; vr < g->variables.size(); vr++)
            if (g->defined[vr]) release(g->variables[vr]);
        return nullptr;
    }
    return g.release();
}

extern "C" void gw_free(gw_t *g) {
    if (!g) return;
    gw_stop(g);
    for (size_t vr = 0; vr < g->variables.size(); vr++)
        if (g->defined[vr]) release(g->variables[vr]);
    delete g;
}

extern "C" gw_variable_t *gw_variable(gw_t *g, uint32_t vr) {
    if (vr >= g->variables.size() || !g->defined[vr]) return nullptr;
    return &g->variables[vr];
}

extern "C" size_t gw_method_count(const gw_t *g) { return g->methods.size(); }

extern "C" uint32_t gw_method_request_clock(const gw_t *g, size_t method) { return g->methods[method]->request_clock; }

extern "C" uint32_t gw_method_response_clock(const gw_t *g, size_t method) {
    return g->methods[method]->response_clock;
}

extern "C" int gw_start(gw_t *g) {
    const char *target = g->var(g->target_vr).v.s[0];
    bool tls = g->var(g->tls_vr).v.b[0];
    auto credentials = tls ? grpc::SslCredentials(grpc::SslCredentialsOptions()) : grpc::InsecureChannelCredentials();
    g->channel = grpc::CreateChannel(target, credentials);
    if (!g->channel) {
        g->logf(3, "cannot create a channel to %s", target);
        return -1;
    }
    g->stub = std::make_unique<grpc::GenericStub>(g->channel);
    g->logf(0, "channel to %s%s", target, tls ? " (TLS)" : "");
    return 0;
}

extern "C" int gw_request(gw_t *g, size_t index) {
    Method &method = *g->methods[index];
    bool asynchronous = g->var(method.asynchronous_vr).v.b[0];
    method.pending += 1;
    g->var(method.pending_vr).v.u32[0] = method.pending;

    if (!g->stub) {
        deliver(g, method, grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "channel not opened"), "");
        return 1;
    }

    std::string bytes;
    try {
        if (!build_request(g, method)->SerializePartialToString(&bytes)) fail("cannot serialize the request");
    } catch (const std::exception &e) {
        deliver(g, method, grpc::Status(grpc::StatusCode::INTERNAL, e.what()), "");
        return 1;
    }

    auto call = std::make_shared<Call>();
    grpc::Slice slice(bytes);
    call->request = grpc::ByteBuffer(&slice, 1);
    double deadline = g->var(g->deadline_vr).v.f64[0];
    if (deadline > 0)
        call->context.set_deadline(std::chrono::system_clock::now() +
                                   std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                       std::chrono::duration<double>(deadline)));
    {
        std::lock_guard<std::mutex> lock(g->mutex);
        g->calls.push_back(call);
    }

    Method *m = &method;
    if (asynchronous) {
        g->stub->UnaryCall(&call->context, method.path, grpc::StubOptions(), &call->request, &call->response,
                           [g, m, call](grpc::Status status) {
                               std::string payload = status.ok() ? dump(call->response) : std::string();
                               std::lock_guard<std::mutex> lock(g->mutex);
                               m->arrived.push_back(Arrival{std::move(status), std::move(payload)});
                               forget(g, call);
                               g->cv.notify_all();
                           });
        return 0;
    }

    g->stub->UnaryCall(&call->context, method.path, grpc::StubOptions(), &call->request, &call->response,
                       [g, call](grpc::Status status) {
                           std::lock_guard<std::mutex> lock(g->mutex);
                           call->status = std::move(status);
                           call->done = true;
                           forget(g, call);
                           g->cv.notify_all();
                       });
    {
        std::unique_lock<std::mutex> lock(g->mutex);
        g->cv.wait(lock, [&call] { return call->done; });
    }
    deliver(g, method, call->status, call->status.ok() ? dump(call->response) : std::string());
    return 1;
}

extern "C" size_t gw_ready(gw_t *g, size_t method) {
    std::lock_guard<std::mutex> lock(g->mutex);
    return g->methods[method]->arrived.size();
}

extern "C" int gw_deliver(gw_t *g, size_t index) {
    Method &method = *g->methods[index];
    Arrival arrival;
    {
        std::lock_guard<std::mutex> lock(g->mutex);
        if (method.arrived.empty()) return 0;
        arrival = std::move(method.arrived.front());
        method.arrived.pop_front();
    }
    deliver(g, method, arrival.status, arrival.payload);
    return 1;
}

extern "C" void gw_stop(gw_t *g) {
    std::unique_lock<std::mutex> lock(g->mutex);
    for (auto &call : g->calls) call->context.TryCancel();
    g->cv.wait(lock, [g] { return g->calls.empty(); });
}
