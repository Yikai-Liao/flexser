#include <flexser/flexser.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Probe A: README.md exact Profile + std::vector<ToolConfig> round-trip in TOML & YAML
struct ToolConfig {
    flexser::Attr<std::string> filename{};
    flexser::Attr<int> timeout = 30;
    std::string args{};
    bool operator==(const ToolConfig&) const = default;
};

struct Profile {
    flexser::Attr<double> version = 1.0;
    std::vector<ToolConfig> tools{};
    bool operator==(const Profile&) const = default;
};

// Probe B: Text<T> round-trip asymmetry in JSON/TOML/YAML
struct TextAnnotated {
    flexser::Attr<std::string> lang{std::string("en")};
    flexser::Text<std::string> body{std::string("hello world")};
};

// Probe C: PullParser statelessness on mismatched tags vs StreamReader/DOM
void run_probes() {
    // 1. README Profile to_toml / to_yaml round-trip check
    Profile p{};
    p.version = 2.0;
    p.tools.push_back(ToolConfig{std::string("clang++"), 60, "-O2"});
    p.tools.push_back(ToolConfig{std::string("g++"), 45, "-O3"});

    const std::string out_toml = flexser::to_toml(p);
    auto back_toml = flexser::from_toml<Profile>(out_toml);
    std::printf("[Probe 1 - README Profile to_toml output]:\n%s---\n", out_toml.c_str());
    std::printf("[Probe 1 - from_toml<Profile> roundtrip match]: %s (tools.size=%zu, tools[0].filename='%s')\n",
                (back_toml && *back_toml == p) ? "YES" : "NO (SILENT DATA LOSS)",
                back_toml ? back_toml->tools.size() : 0,
                (back_toml && !back_toml->tools.empty()) ? back_toml->tools[0].filename.get().c_str() : "");

    const std::string out_yaml = flexser::to_yaml(p);
    auto back_yaml = flexser::from_yaml<Profile>(out_yaml);
    std::printf("[Probe 1b - from_yaml<Profile> roundtrip match]: %s\n",
                (back_yaml && *back_yaml == p) ? "YES" : "NO");

    // 2. Text<T> JSON serialization vs deserialization asymmetry
    TextAnnotated ta{};
    const std::string ta_json = flexser::to_json(ta);
    auto ta_from_json = flexser::from_json<TextAnnotated>(ta_json);
    std::printf("[Probe 2 - Text<T> to_json]: %s -> from_json body='%s' (expected 'hello world')\n",
                ta_json.c_str(),
                ta_from_json ? ta_from_json->body.get().c_str() : "<err>");

    // 3. Repeated escaped XML attribute read mutating const Document arena
    auto esc_doc = flexser::xml::parse("<item title=\"A &amp; B\"/>");
    esc_doc->materialize_escapes();
    const size_t mem_after_materialize = esc_doc->memory_bytes_used();
    for (int i = 0; i < 100; ++i) {
        (void)esc_doc->root().attr("title").value();
    }
    const size_t mem_after_100_reads = esc_doc->memory_bytes_used();
    std::printf("[Probe 3 - Escaped Attr const reads]: mem_after_materialize=%zu, mem_after_100_attr_reads=%zu (delta=+%zu bytes)\n",
                mem_after_materialize, mem_after_100_reads, mem_after_100_reads - mem_after_materialize);

    // 4. Default validate_utf8 = false on parse() / from_toml()
    std::string invalid_u8_toml = "name = \"\xC0\xAF\"\n";
    auto u8_default = flexser::toml::parse(invalid_u8_toml);
    auto u8_strict  = flexser::toml::parse(invalid_u8_toml, true);
    std::printf("[Probe 4 - Default UTF-8 check]: toml::parse(default)=%s, toml::parse(validate=true)=%s\n",
                u8_default ? "ACCEPTED" : "REJECTED",
                u8_strict ? "ACCEPTED" : "REJECTED");

    // 5. INI string with ';' or '#' comment delimiter round-trip
    struct IniNote { std::string note{}; };
    IniNote orig_ini{"host=db;port=5432 # primary"};
    const std::string ini_s = flexser::to_ini(orig_ini);
    auto rt_ini = flexser::from_ini<IniNote>(ini_s);
    std::printf("[Probe 5 - INI ';'/'#' roundtrip]: orig='%s' -> roundtrip='%s'\n",
                orig_ini.note.c_str(), rt_ini ? rt_ini->note.c_str() : "<err>");

    // 6. PullParser vs StreamReader on mismatched tag <a></b>
    flexser::xml::PullParser pp("<a></b>");
    while (pp.next()) {}
    std::printf("[Probe 6 - PullParser('<a></b>')]: has_error=%s (stateless scanner vs StreamReader/DOM stack)\n",
                pp.has_error() ? "true" : "false");

    // 7. detect_format / parse(Auto) misclassifies TOML starting with '# comment'
    constexpr std::string_view kCommentedToml = "# header comment\nport = 8080\n";
    const flexser::Format detected = flexser::detect_format(kCommentedToml);
    auto auto_res = flexser::parse(kCommentedToml);
    std::printf("[Probe 7 - detect_format('# comment\\nport = 8080')]: detected=%s, flexser::parse(Auto)=%s\n",
                detected == flexser::Format::Yaml ? "Format::Yaml (WRONG)" : "Format::Toml",
                auto_res ? "OK" : auto_res.error().message().data());
}

} // namespace

int main() {
    run_probes();
    return 0;
}
