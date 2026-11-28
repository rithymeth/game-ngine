#include "aether/script/loc_api.h"

#include "aether/loc/localization.h"
#include "aether/loc/localize.h"

#include <cmath>

namespace aether::script {

namespace {

using loc::Localize;

bool NeedString(NativeCall& c, usize i, const char* what) {
    if (c.IsString(i)) return true;
    c.Fail(std::string("Localization: ") + what + " must be a string");
    return false;
}

void Install(LuauHost& host, loc::Localization* localization, bool bound) {
    const auto def = [&](const char* name, NativeFunction fn) {
        if (!bound) {
            host.RegisterNative("Localization", name, std::move(fn));
            return;
        }
        host.RegisterNative("Localization", name, [localization, fn = std::move(fn)](NativeCall& c) {
            loc::LocalizationScope scope(localization);
            fn(c);
        });
    };

    def("GetText", [](NativeCall& c) {
        if (!NeedString(c, 0, "the key")) return;
        c.Return(Localize::GetText(c.String(0), c.IsString(1) ? c.String(1) : std::string()));
    });
    def("Format", [](NativeCall& c) {
        if (!NeedString(c, 0, "the key") || !NeedString(c, 1, "the default") || !NeedString(c, 2, "the argument name")) return;
        if (c.IsNumber(3)) {
            const f64 v = c.Number(3);
            if (v == std::floor(v) && std::fabs(v) < 2147483647.0) {
                c.Return(Localize::FormatInt(c.String(0), c.String(1), c.String(2), static_cast<i32>(v)));
            } else {
                const loc::Localization* l = loc::LocalizationScope::Current();
                loc::FormatArgs args{{c.String(2), v}};
                c.Return(l ? l->Text(c.String(0), c.String(1), &args) : loc::Format(c.String(1).empty() ? c.String(0) : c.String(1), "en", args));
            }
        } else if (c.IsString(3)) {
            c.Return(Localize::FormatString(c.String(0), c.String(1), c.String(2), c.String(3)));
        } else {
            c.Fail("Localization: the value must be a number or a string");
        }
    });
    def("HasText", [](NativeCall& c) {
        if (NeedString(c, 0, "the key")) c.Return(Localize::HasText(c.String(0)));
    });
    def("SetLanguage", [](NativeCall& c) {
        if (NeedString(c, 0, "the language")) Localize::SetLanguage(c.String(0));
    });
    def("GetLanguage", [](NativeCall& c) { c.Return(Localize::GetLanguage()); });
}

} // namespace

void InstallLocApi(LuauHost& host) { Install(host, nullptr, false); }
void InstallLocApi(LuauHost& host, loc::Localization* localization) { Install(host, localization, true); }

} // namespace aether::script
