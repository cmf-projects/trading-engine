#include "config/config.hpp"

#include <exception>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

[[nodiscard]] std::string WriteTemp(const std::string& body) {
    const std::string path = "/tmp/te-config-" + std::to_string(::getpid()) + ".toml";
    std::ofstream out(path);
    out << body;
    return path;
}

void ExpectThrow(const std::string& body, const char* what) {
    const std::string path = WriteTemp(body);
    bool threw = false;
    try {
        (void)te::LoadConfig(path);
    } catch (const std::exception& ex) {
        threw = true;
        CHECK(std::string(ex.what()).find(what) != std::string::npos);
    }
    CHECK(threw);
    ::unlink(path.c_str());
}

void TestReadsBothKeys() {
    const std::string path = WriteTemp(
        "uds_path = \"/tmp/cmf-population.sock\"\n"
        "population_id = \"te-1\"\n");
    const te::Config cfg = te::LoadConfig(path);
    CHECK(cfg.uds_path == "/tmp/cmf-population.sock");
    CHECK(cfg.population_id == "te-1");
    ::unlink(path.c_str());
}

void TestMissingFile() {
    bool threw = false;
    try {
        (void)te::LoadConfig("/tmp/te-config-missing.toml");
    } catch (const std::exception& ex) {
        threw = true;
        CHECK(std::string(ex.what()).find("not found") != std::string::npos);
    }
    CHECK(threw);
}

}  // namespace

int main() {
    TestReadsBothKeys();
    TestMissingFile();
    ExpectThrow("uds_path = \"/tmp/x.sock\"\n", "population_id");
    ExpectThrow("population_id = \"te-1\"\n", "uds_path");
    ExpectThrow("uds_path = \"/tmp/x.sock\"\npopulation_id = \"te/1\"\n", "population_id");
    ExpectThrow("uds_path = \"\"\npopulation_id = \"te-1\"\n", "uds_path");
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
