// ue3res.1: Unreal Engine 3's SETRES route read out of the game's code (scene_feed/ue3_policy.h), on excerpts of the two
// XCOM 2 executables it was written against: the start of UGameViewportClient::Exec and its SETRES branch, from the
// instruction that loads the literal's address. XCOM 2 War of the Chosen keeps `this` in rdi, XCOM 2 in r14.
#include "scene_feed/ue3_policy.h"
#include <cstdio>
#include <string>
#include <vector>

using namespace scene_feed::ue3_policy;

namespace
{
int failures = 0;
void Check(bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++failures;
}

std::vector<uint8_t> Bytes(const char* hex)
{
    std::vector<uint8_t> out;
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (const char* at = hex; at[0] && at[1]; at += 2) out.push_back(uint8_t(nibble(at[0]) * 16 + nibble(at[1])));
    return out;
}

// XCOM 2 War of the Chosen (XCom2.exe, SHA-256 d830aad0...): Exec at RVA 0x588180, the literal's load at 0x58a039.
// XCOM 2 (XCom2.exe of the base game): Exec at RVA 0x55f6d0, the literal's load at 0x561364.
// WotcPrologue: 256 bytes
const char kWotcPrologue[] =
    "488bc45556574154415541564157488da808f3ffff4881ecc00d000048c74518feffffff488958200f2970b8488b05bd"
    "996d014833c4488985a00c00004d8be0488bf94889542440488b49304881c1f0000000488b01ff1085c0757c488b4798"
    "4533c94d8bc4488b542440488d4f98ff907802000085c0755f488b0db0bb89014883c160488b014d8bc4488b542440ff"
    "1085c075434d8bc4488b542440488d0d50e76901e8f76ab3ff85c0752b448d4001488d15c04cfb00488d4c2440e8eee1"
    "bdff85c0741c33f6393512e08901400f94c6893508e08901b801000000e92732000041b801000000488d15794dfb0048"
    "8d4c2440e8b7e1bdff85c00f84871000";
// WotcSetres: 512 bytes
const char kWotcSetres[] =
    "488d15904dfb00488d4c2440e8e6c3bdff85c00f846901000048837f08000f84fbe1ffff48837f10000f84f0e1ffff48"
    "8b4c2440ff157db0dd00448bf8ba78000000488b4c2440ff15aaaddd00488b4c24404885c07411ba78000000ff1595ad"
    "dd00488d5802eb2dba58000000ff1584addd004885c07416ba58000000488b4c2440ff156faddd00488d5802eb07488d"
    "1d7e30fb00488bcbff1519b0dd00448be048895c2440488b4f08488b11ff92d0000000448bf04883cbff8bf38d537848"
    "8b4c2440ff152daddd004885c075738d5358488b4c2440ff151aaddd004885c075608d5367488b4c2440ff1507addd00"
    "4885c075458d5347488b4c2440ff15f4acdd004885c075328d5363488b4c2440ff15e1acdd004885c075138d5343488b"
    "4c2440ff15ceacdd004885c0741933f6448bf6be01000000eb0d33f6448d7601eb0533f6448bf64585ff0f84cfe0ffff"
    "4585e40f84c6e0ffff488b4f10488b01895c2430895c242889742420458bce458bc4418bd7ff5008b801000000e9ce12"
    "000041b801000000488d15804dfb00488d4c2440e85ec2bdff85c00f84a3000000e8f12ed8ffc705ffbf890101000000"
    "8b05c1c4690189055b536f0133f68935b3c46901488b4c2440ff15e8aedd008bc883f8027d0cc70507e56a0102000000"
    "eb10b8800000003bc80f4cc18905f5e46a01ba20000000488b4c2440ff15f5ab";
// BasePrologue: 256 bytes
const char kBasePrologue[] =
    "488bc45556574154415541564157488da8f8f2ffff4881ecd00d000048c74518feffffff488958200f2970b80f2978a8"
    "488b0579b860014833c4488985a00c00004d8be84c8bf14889542440488b49304881c1f0000000488b01ff1085c0757c"
    "498b46984533c94d8bc5488b542440498d4e98ff907002000085c0755f488b0da4f99f014883c160488b014d8bc5488b"
    "542440ff1085c075434d8bc5488b542440488d0d04225d01e8a311b5ff85c0752b448d4001488d15acbffb00488d4c24"
    "40e89a73bfff85c0741c33f639353e1ca001400f94c68935341ca001b801000000e98e2f000041b801000000488d1595"
    "c0fb00488d4c2440e86373bfff85c00f";
// BaseSetres: 512 bytes
const char kBaseSetres[] =
    "488d15f566fb00488d4c2440e8bb57bfff85c00f846201000049837e08000f8424e4ffff49837e10000f8419e4ffff48"
    "8b4c2440ff15ea19df00448bf8ba78000000488b4c2440ff159719df00488b4c24404885c07411ba78000000ff158219"
    "df00488d5802eb2dba58000000ff157119df004885c07416ba58000000488b4c2440ff155c19df00488d5802eb07488d"
    "1df362fb00488bcbff158619df00448be048895c2440498b4e08488b11ff92d00000008bd84883cfff8bf78d5778488b"
    "4c2440ff151b19df004885c075738d5758488b4c2440ff150819df004885c075608d5767488b4c2440ff15f518df0048"
    "85c075448d5747488b4c2440ff15e218df004885c075318d5763488b4c2440ff15cf18df004885c075138d5743488b4c"
    "2440ff15bc18df004885c0741833f68bdebe01000000eb0dbb0100000033f6eb0433f68bde4585ff0f84fae2ffff4585"
    "e40f84f1e2ffff498b4e10488b01897c2430897c242889742420448bcb458bc4418bd7ff5008e90af8ffff41b8010000"
    "00488d153c66fb00488d4c2440e83a56bfff85c00f84a4000000e82da3d9ffc705f3fe9f01010000008b0591fd5c0189"
    "05b7e8860133f6893583fd5c01488b4c2440ff155c18df008bc883f8027d0cc705fb1b5e0102000000eb10b880000000"
    "3bc80f4cc18905e91b5e01ba20000000488b4c2440ff15e917df004885c0742f";

void Decodes(const char* name, const char* prologueHex, const char* setresHex, uint8_t reg, uint32_t load, int32_t disp)
{
    const std::vector<uint8_t> prologueBytes = Bytes(prologueHex), setresBytes = Bytes(setresHex);
    Check(prologueBytes.size() == kPrologueBytes && setresBytes.size() == kBranchBytes, std::string(name) + ": excerpt sizes");
    const Prologue prologue = DecodePrologue(prologueBytes.data(), prologueBytes.size());
    Check(prologue.ok, std::string(name) + ": prologue decodes (" + prologue.why + ")");
    Check(prologue.thisRegister == reg && prologue.thisAdjust == 0x68, std::string(name) + ": `this` register and the client's FExec part");
    Check(prologue.engineLoad == load && prologue.engineDisp == disp && prologue.engineExec == 0x60,
        std::string(name) + ": GEngine's load and its FExec part");
    const Branch branch = DecodeSetres(setresBytes.data(), setresBytes.size(), prologue.thisRegister);
    Check(branch.ok, std::string(name) + ": SETRES branch decodes (" + branch.why + ")");
    Check(branch.viewport == 8 && branch.frame == 0x10, std::string(name) + ": Viewport +8, ViewportFrame +0x10");
    Check(branch.isFullscreen == 0xD0 && branch.resize == 8, std::string(name) + ": IsFullscreen vtable+0xD0, Resize vtable+8");
    // Read through another register, the branch is not the one this function's `this` reads.
    const Branch other = DecodeSetres(setresBytes.data(), setresBytes.size(), uint8_t(reg == 7 ? 14 : 7));
    Check(!other.ok, std::string(name) + ": the branch read through another register is refused");
    // Short excerpts are refused, never read past.
    Check(!DecodePrologue(prologueBytes.data(), 16).ok && !DecodeSetres(setresBytes.data(), 32, reg).ok,
        std::string(name) + ": short excerpts refused");
}

void Damaged()
{
    // Without the second member check (cmp [this + 0x10], 0 turned into a cmp with 1), the branch is no route.
    std::vector<uint8_t> setres = Bytes(kWotcSetres);
    bool changed = false;
    for (size_t i = 0; i + 5 <= 0x40; ++i)
        if (setres[i] == 0x48 && setres[i + 1] == 0x83 && setres[i + 2] == 0x7F && setres[i + 3] == 0x10 && setres[i + 4] == 0x00) {
            setres[i + 4] = 0x01;
            changed = true;
        }
    Check(changed, "damaged: the second member check was there to change");
    const Branch branch = DecodeSetres(setres.data(), setres.size(), 7);
    Check(!branch.ok && std::string(branch.why) == "no_member_checks", "damaged: no member checks, no route");
    // Without GEngine's load the prologue is no route.
    std::vector<uint8_t> prologue = Bytes(kWotcPrologue);
    for (size_t i = 0; i + 3 <= prologue.size(); ++i)
        if (prologue[i] == 0x48 && prologue[i + 1] == 0x8B && prologue[i + 2] == 0x0D) prologue[i + 2] = 0x05;
    const Prologue decoded = DecodePrologue(prologue.data(), prologue.size());
    Check(!decoded.ok && std::string(decoded.why) == "no_engine_load", "damaged: no GEngine load, no route");
}

void Registers()
{
    const uint8_t rdi[] = {0x48, 0x8B, 0xF9}, r14[] = {0x4C, 0x8B, 0xF1}, rcx[] = {0x48, 0x8B, 0xC9}, rsp[] = {0x48, 0x8B, 0xE1},
        load[] = {0x48, 0x8B, 0x79};
    Check(MoveFromRcx(rdi) == 7 && MoveFromRcx(r14) == 14, "mov rdi, rcx and mov r14, rcx");
    Check(MoveFromRcx(rcx) == kNoRegister && MoveFromRcx(rsp) == kNoRegister && MoveFromRcx(load) == kNoRegister,
        "rcx to itself, rsp, and a load from memory are not `this` kept");
    Check(OnRegister(0x48, 0x7F, 7, 7) && OnRegister(0x49, 0x7E, 14, 7) && !OnRegister(0x48, 0x7E, 14, 7) && !OnRegister(0x49, 0x7C, 12, 7),
        "[reg + disp8] forms: rdi, r14; not r14 without REX.B, not r12 (needs a SIB)");
}

void Monitor()
{
    Check(CoversMonitor(0, 0, 3840, 2160, 0, 0, 3840, 2160), "a window over its whole monitor");
    Check(CoversMonitor(-8, -8, 3848, 2168, 0, 0, 3840, 2160), "a maximized window's frame beyond the monitor");
    Check(!CoversMonitor(0, 0, 1280, 720, 0, 0, 3840, 2160), "a 1280x720 window on a 4K monitor");
    Check(CoversMonitor(3840, 0, 5760, 1080, 3840, 0, 5760, 1080) && !CoversMonitor(0, 0, 1920, 1080, 3840, 0, 5760, 1080),
        "the second monitor's own rectangle");
}
}

int main()
{
    Decodes("XCOM 2 War of the Chosen", kWotcPrologue, kWotcSetres, 7, 0x79, 0x189bbb0);
    Decodes("XCOM 2", kBasePrologue, kBaseSetres, 14, 0x7d, 0x19ff9a4);
    Damaged();
    Registers();
    Monitor();
    std::printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
