// test_validity.cc: the validation-record loader against fixed records (build line in tv.sh)
#include "common/validity.h"
#include <yaml-cpp/yaml.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static std::string g_dir;
namespace pimid { namespace params { std::string paramsDir() { return g_dir; } } }
static int fails = 0;
static void expect(bool ok, const std::string& what) { std::cout << (ok ? "PASS " : "FAIL ") << what << std::endl; if (!ok) fails++; }
static void put(const std::string& rel, const std::string& text) {
    const std::string p = g_dir + "/" + rel;
    std::string d = p.substr(0, p.rfind('/'));
    if (std::system(("mkdir -p " + d).c_str())) std::exit(97);
    std::ofstream(p) << text;
}
static const char* kRec =
    "validity: 1\nsubject: { kind: host, preset: zen4 }\nparts:\n"
    "  - part: l3.other_die\n    checks:\n"
    "      - test: EXPECT_l3b\n        sha256: fa9c09f8058d5a067da9cf146bcaf862d9bc42afc0a5380accb96c92f36edba0\n"
    "        measured: EPYC 9684X, l3m after\n        quantity: load to use (ns)\n        tolerance_pct: 15\n        result: pass\n        value: 70.1\n        release: 1.14.27\n"
    "        range:\n          - { key: \"system.hosts[].num_cores\", min: 1, max: 96 }\n          - { key: memory.technology, values: [DDR5] }\n"
    "          - { key: \"system.hosts[].cache.l3_kb\", min: 98304, max: 98304, absent: inside }\n";
static bool known(const std::string& k) { return k == "system.hosts[].num_cores" || k == "memory.technology" || k == "system.hosts[].cache.l3_kb"; }
/* runs body in a child: returns its exit code and its stdout+stderr */
template <class F> static int child(F body, std::string& out) {
    const std::string f = g_dir + "/out.txt";
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) { if (!freopen(f.c_str(), "w", stdout)) _exit(98); dup2(fileno(stdout), 2); body(); std::cout.flush(); _exit(0); }
    int st = 0; waitpid(pid, &st, 0);
    std::ifstream in(f); std::stringstream ss; ss << in.rdbuf(); out = ss.str();
    return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}
int main() {
    char tmpl[] = "/tmp/tvXXXXXX"; g_dir = mkdtemp(tmpl);
    put("host/zen4.yaml", "x: 1\n"); put("dram/ddr5.yaml", "x: 1\n"); put("validity/host/zen4.yaml", kRec);
    const char* cfgIn = "memory: { technology: DDR5 }\nsystem:\n  hosts:\n    - { preset: zen4, num_cores: 96 }\n    - { preset: other, num_cores: 512 }\n";
    const char* cfgOut = "memory: { technology: HBM3 }\nsystem:\n  hosts:\n    - { preset: zen4, num_cores: 128, cache: { l3_kb: 32768 } }\n";
    std::string o;
    int rc = child([&] { pimid::validity::setConfig(YAML::Load(cfgIn), known); pimid::validity::noteRecord(g_dir + "/host/zen4.yaml");
                         pimid::validity::noteRecord(g_dir + "/dram/ddr5.yaml"); pimid::validity::noteRecord(g_dir + "/host/zen4.yaml");
                         pimid::validity::report(std::cout); pimid::validity::report(std::cout); }, o);
    std::cout << o;
    expect(rc == 0 && o.find("host/zen4: 1 part(s), 1 check(s)") != std::string::npos, "a record that is read is listed with its checks");
    expect(o.find("dram/ddr5: no validation record") != std::string::npos, "a record without a validation record is named");
    expect(o.find("WARNING") == std::string::npos, "inside every range (the other preset's host is not checked against it): no warning");
    expect(o.find("1 of 2 parameter record(s)") != std::string::npos && o.find("1 of 2", o.find("1 of 2") + 1) == std::string::npos, "each record once, the report once");
    rc = child([&] { pimid::validity::setConfig(YAML::Load(cfgOut), known); pimid::validity::noteRecord(g_dir + "/host/zen4.yaml"); pimid::validity::report(std::cout); }, o);
    std::cout << o;
    expect(o.find("system.hosts[0].num_cores = 128, outside") != std::string::npos, "a number above max is warned with its place");
    expect(o.find("memory.technology = HBM3, outside") != std::string::npos, "a word not listed is warned");
    expect(o.find("system.hosts[0].cache.l3_kb = 32768") != std::string::npos && o.find("3 warning(s)") != std::string::npos, "three warnings");
    rc = child([&] { pimid::validity::setConfig(YAML::Load(std::string(cfgIn) + "simulation: { validity_report: off }\n"), known); pimid::validity::noteRecord(g_dir + "/host/zen4.yaml"); pimid::validity::report(std::cout); }, o);
    expect(rc == 0 && o.empty(), "validity_report off: no line");
    rc = child([&] { pimid::validity::setConfig(YAML::Load(std::string(cfgIn) + "simulation: { validity_report: maybe }\n"), known); }, o);
    expect(rc == 2 && o.find("validity_report is on or off") != std::string::npos, "a wrong report value stops the run");
    rc = child([&] { pimid::validity::noteRecord(g_dir + "/host/zen4.yaml"); pimid::validity::report(std::cout); }, o);
    expect(rc == 0 && o.empty(), "no configuration read: no line");
    std::string bad = kRec; bad.replace(bad.find("memory.technology"), 17, "memory.tecnology");
    put("validity/host/zen4.yaml", bad);
    rc = child([&] { pimid::validity::setConfig(YAML::Load(cfgIn), known); }, o);
    expect(rc == 2 && o.find("'memory.tecnology' is not a configuration key") != std::string::npos, "a record naming an unknown key stops the run, naming it");
    bad = kRec; bad.replace(bad.find("result: pass"), 12, "result: good");
    put("validity/host/zen4.yaml", bad);
    rc = child([&] { pimid::validity::setConfig(YAML::Load(cfgIn), known); }, o);
    expect(rc == 2 && o.find("result is pass, miss or partial") != std::string::npos, "a wrong result word stops the run");
    bad = kRec; bad.replace(bad.find("preset: zen4"), 12, "preset: zen5");
    put("validity/host/zen4.yaml", bad);
    rc = child([&] { pimid::validity::setConfig(YAML::Load(cfgIn), known); }, o);
    expect(rc == 2 && o.find("subject must name the record's own place") != std::string::npos, "a record in the wrong place stops the run");
    bad = std::string(kRec) + "extra: 1\n";
    put("validity/host/zen4.yaml", bad);
    rc = child([&] { pimid::validity::setConfig(YAML::Load(cfgIn), known); }, o);
    expect(rc == 2 && o.find("unknown field 'extra'") != std::string::npos, "an unknown field stops the run, naming it");
    if (std::system(("rm -rf " + g_dir).c_str())) fails++;
    std::cout << (fails ? "FAILED " : "ALL PASS ") << fails << std::endl;
    return fails ? 1 : 0;
}
