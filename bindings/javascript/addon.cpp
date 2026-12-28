// Plain Node-API (no V8 headers or package-manager dependencies).
#include <node_api.h>
#include "../cpp/pglite.hpp"

namespace {
void check(napi_status status) {
    if (status != napi_ok) throw std::runtime_error("Node-API operation failed");
}

struct HandleScope {
    napi_env env;
    napi_handle_scope scope;

    explicit HandleScope(napi_env e) : env(e) {
        check(napi_open_handle_scope(env, &scope));
    }
    ~HandleScope() { napi_close_handle_scope(env, scope); }
    HandleScope(const HandleScope&) = delete;
    HandleScope& operator=(const HandleScope&) = delete;
};

napi_value string(napi_env env, const std::string& s) {
    napi_value v;
    check(napi_create_string_utf8(env, s.data(), s.size(), &v));
    return v;
}

std::string text(napi_env env, napi_value value) {
    size_t len;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &len) != napi_ok)
        throw std::invalid_argument("expected a string");
    std::string s(len, '\0');
    check(napi_get_value_string_utf8(env, value, s.data(), len + 1, &len));
    return s;
}

template <typename Body>
napi_value guarded(napi_env env, Body body) {
    try {
        return body();
    } catch (const pglite::Error& ex) {
        napi_throw_error(env, ex.sqlstate.empty() ? nullptr : ex.sqlstate.c_str(), ex.what());
    } catch (const std::invalid_argument& ex) {
        napi_throw_type_error(env, nullptr, ex.what());
    } catch (const std::exception& ex) {
        napi_throw_error(env, nullptr, ex.what());
    }
    return nullptr;
}

void finalize(napi_env, void* data, void*) {
    delete static_cast<pglite::Database*>(data);
}

napi_value construct(napi_env env, napi_callback_info info) {
    return guarded(env, [&] {
        napi_value self, path, target;
        size_t argc = 1;
        check(napi_get_new_target(env, info, &target));
        check(napi_get_cb_info(env, info, &argc, &path, &self, nullptr));
        if (!target || argc != 1) throw std::invalid_argument("use new Database(path)");
        auto db = std::make_unique<pglite::Database>(text(env, path));
        check(napi_wrap(env, self, db.get(), finalize, nullptr, nullptr));
        db.release();
        return self;
    });
}

pglite::Database& unwrap(napi_env env, napi_value self) {
    void* ptr;
    check(napi_unwrap(env, self, &ptr));
    return *static_cast<pglite::Database*>(ptr);
}

napi_value query(napi_env env, napi_callback_info info) {
    return guarded(env, [&] {
        napi_value self, args[2], output, columns, rows, null_value;
        size_t argc = 2;
        check(napi_get_cb_info(env, info, &argc, args, &self, nullptr));
        if (!argc) throw std::invalid_argument("expected query(sql, params?)");
        pglite::Row params;
        if (argc == 2) {
            uint32_t count;
            if (napi_get_array_length(env, args[1], &count) != napi_ok || count > 65535)
                throw std::invalid_argument("params must be an array of up to 65535 strings or nulls");
            for (uint32_t i = 0; i < count; ++i) {
                napi_value value;
                napi_valuetype type;
                check(napi_get_element(env, args[1], i, &value));
                check(napi_typeof(env, value, &type));
                if (type == napi_null) params.emplace_back(std::nullopt);
                else params.emplace_back(text(env, value));
            }
        }
        auto result = unwrap(env, self).query(text(env, args[0]), params);
        check(napi_create_object(env, &output));
        check(napi_get_null(env, &null_value));
        check(napi_create_array_with_length(env, result.columns.size(), &columns));
        for (size_t i = 0; i < result.columns.size(); ++i)
            check(napi_set_element(env, columns, i, string(env, result.columns[i])));
        check(napi_create_array_with_length(env, result.rows.size(), &rows));
        for (size_t i = 0; i < result.rows.size(); ++i) {
            HandleScope scope(env);
            napi_value row;
            const auto& values = result.rows[i];
            check(napi_create_array_with_length(env, values.size(), &row));
            for (size_t j = 0; j < values.size(); ++j) {
                auto value = values[j] ? string(env, *values[j]) : null_value;
                check(napi_set_element(env, row, j, value));
            }
            check(napi_set_element(env, rows, i, row));
        }
        check(napi_set_named_property(env, output, "columns", columns));
        check(napi_set_named_property(env, output, "rows", rows));
        return output;
    });
}

napi_value close_db(napi_env env, napi_callback_info info) {
    return guarded(env, [&] {
        napi_value self, undefined;
        check(napi_get_cb_info(env, info, nullptr, nullptr, &self, nullptr));
        unwrap(env, self).close();
        check(napi_get_undefined(env, &undefined));
        return undefined;
    });
}
} // namespace

NAPI_MODULE_INIT() {
    return guarded(env, [&] {
        const napi_property_descriptor methods[] = {
            {"query", nullptr, query, nullptr, nullptr, nullptr, napi_default, nullptr},
            {"close", nullptr, close_db, nullptr, nullptr, nullptr, napi_default, nullptr}
        };
        napi_value klass;
        check(napi_define_class(env, "Database", NAPI_AUTO_LENGTH, construct,
                                nullptr, 2, methods, &klass));
        check(napi_set_named_property(env, exports, "Database", klass));
        return exports;
    });
}
