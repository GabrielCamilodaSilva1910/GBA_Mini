// gba_mini.cpp - Emulador de Game Boy Advance simplificado (C++17 + SDL2), arquivo unico.
//
// Compilar:  g++ -O2 -std=c++17 src/gba_mini.cpp -o gba_mini.exe -I./SDL2/x86_64-w64-mingw32/include -L./SDL2/x86_64-w64-mingw32/lib -static-libgcc -static-libstdc++ -lmingw32 -lSDL2main -lSDL2 -lcomdlg32 -mwindows

#include <SDL2/SDL.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

// =============================================================== Estado global
static u8 bios[0x4000], ewram[0x40000], iwram[0x8000], io[0x400], pram[0x400], vram[0x18000], oam[0x400];
static u8 rom[0x2000000];
static u32 romSize;

static inline u16 io16(u32 o) { return (u16)(io[o] | io[o + 1] << 8); }
static inline u32 io32(u32 o) { return io16(o) | (u32)io16(o + 2) << 16; }

static void irq(u32 mask)
{
    u16 v = io16(0x202) | mask;
    io[0x202] = v & 0xFF;
    io[0x203] = v >> 8;
}

struct Timer
{
    u32 counter = 0, acc = 0;
} tmr[4];
struct Dma
{
    u32 src = 0, dst = 0, cnt = 0, n = 0;
    bool active = false;
} dma[4];

static bool N, Z, C, V, T, Ibit, Fbit;
static u32 mode = 0x13;
static u32 r[16];
static u32 bankSp[6], bankLr[6], spsr[6];
static bool branched, halted, intrWait;
static u16 intrMask;
static int refX[2], refY[2];
static bool refDirty[2] = {true, true};

// ===================================================================== Som (APU)
struct Chan
{
    bool on = false;
    int timer = 0, pos = 0, len = 0, vol = 0, envTimer = 0;
    double acc = 0;
};
static Chan sqr[2], wav, nse;
static int sweepShadow, sweepTimer;
static bool sweepEn;
static u32 lfsr = 0x7FFF;
static u8 waveRam[2][16];
struct Fifo
{
    s8 buf[32] = {};
    int rd = 0, wr = 0, cnt = 0;
    s8 sample = 0;
};
static Fifo fifo[2];
static int fAcc[2], psgCyc, fsCyc, fsStep, sndRate;
static u64 sndAcc;
static std::vector<s16> audioBuf;
static const u8 dutyTab[4] = {0x01, 0x81, 0x87, 0x7E};
static void dmaFifo(int f);

static inline int sqFreq(int k) { return io16(k ? 0x6C : 0x64) & 0x7FF; }
static int noisePeriod()
{
    int rr = io[0x7C] & 7, s = io[0x7C] >> 4;
    return (rr ? rr * 64 : 32) << s;
}
static void noiseStep()
{
    u32 x = (lfsr ^ (lfsr >> 1)) & 1;
    lfsr = (lfsr >> 1) | (x << 14);
    if (io[0x7C] & 8)
        lfsr = (lfsr & ~0x40u) | (x << 6);
}
static int waveLevel()
{
    int pos = wav.pos, sel = (io[0x70] >> 6) & 1, bank = (io[0x70] & 0x20) ? (sel + (pos >> 5)) & 1 : sel;
    u8 b = waveRam[bank][(pos & 31) >> 1];
    int s = (pos & 1) ? b & 15 : b >> 4;
    u8 vh = io[0x73];
    if (vh & 0x80)
        return s * 3 / 4;
    static const int sh[4] = {4, 0, 1, 2};
    return s >> sh[(vh >> 5) & 3];
}

static int sweepCalc()
{
    int d = sweepShadow >> (io[0x60] & 7);
    int n = (io[0x60] & 8) ? sweepShadow - d : sweepShadow + d;
    if (n > 2047)
        sqr[0].on = false;
    return n;
}
static void sweepStep()
{
    if (--sweepTimer > 0)
        return;
    int per = (io[0x60] >> 4) & 7;
    sweepTimer = per ? per : 8;
    if (!sweepEn || !per)
        return;
    int n = sweepCalc();
    if (n <= 2047 && (io[0x60] & 7))
    {
        sweepShadow = n;
        io[0x64] = n & 0xFF;
        io[0x65] = (io[0x65] & 0xF8) | (n >> 8);
        sweepCalc();
    }
}
static void envStep(Chan &c, u8 e)
{
    int p = e & 7;
    if (!p)
        return;
    if (--c.envTimer <= 0)
    {
        c.envTimer = p;
        if (e & 8)
        {
            if (c.vol < 15)
                c.vol++;
        }
        else if (c.vol > 0)
            c.vol--;
    }
}
static void lenStep(Chan &c, bool en)
{
    if (en && c.len > 0 && --c.len == 0)
        c.on = false;
}

static void trigSq(int k)
{
    Chan &c = sqr[k];
    u8 e = io[k ? 0x69 : 0x63];
    c.on = (e & 0xF8) != 0;
    if (!c.len)
        c.len = 64;
    c.timer = (2048 - sqFreq(k)) * 16;
    c.vol = e >> 4;
    c.envTimer = (e & 7) ? (e & 7) : 8;
    if (k == 0)
    {
        int sh = io[0x60] & 7, per = (io[0x60] >> 4) & 7;
        sweepShadow = sqFreq(0);
        sweepTimer = per ? per : 8;
        sweepEn = per || sh;
        if (sh)
            sweepCalc();
    }
}
static void trigWave()
{
    wav.on = (io[0x70] & 0x80) != 0;
    if (!wav.len)
        wav.len = 256;
    wav.timer = (2048 - (io16(0x74) & 0x7FF)) * 8;
    wav.pos = 0;
}
static void trigNoise()
{
    u8 e = io[0x79];
    nse.on = (e & 0xF8) != 0;
    if (!nse.len)
        nse.len = 64;
    nse.vol = e >> 4;
    nse.envTimer = (e & 7) ? (e & 7) : 8;
    lfsr = 0x7FFF;
    nse.timer = noisePeriod();
}

static void soundReset()
{
    sqr[0] = sqr[1] = wav = nse = Chan();
    fifo[0] = fifo[1] = Fifo();
    fsCyc = fsStep = 0;
    sweepEn = false;
}
static void fifoPush(int f, u8 v)
{
    Fifo &q = fifo[f];
    if (q.cnt < 32)
    {
        q.buf[q.wr] = (s8)v;
        q.wr = (q.wr + 1) & 31;
        q.cnt++;
    }
}
static void soundWrite(u32 o, u8 v, u8 old)
{
    switch (o)
    {
    case 0x62:
        sqr[0].len = 64 - (v & 63);
        break;
    case 0x63:
        if (!(v & 0xF8))
            sqr[0].on = false;
        break;
    case 0x65:
        if (v & 0x80)
            trigSq(0);
        io[o] &= 0x7F;
        break;
    case 0x68:
        sqr[1].len = 64 - (v & 63);
        break;
    case 0x69:
        if (!(v & 0xF8))
            sqr[1].on = false;
        break;
    case 0x6D:
        if (v & 0x80)
            trigSq(1);
        io[o] &= 0x7F;
        break;
    case 0x70:
        if (!(v & 0x80))
            wav.on = false;
        break;
    case 0x72:
        wav.len = 256 - v;
        break;
    case 0x75:
        if (v & 0x80)
            trigWave();
        io[o] &= 0x7F;
        break;
    case 0x78:
        nse.len = 64 - (v & 63);
        break;
    case 0x79:
        if (!(v & 0xF8))
            nse.on = false;
        break;
    case 0x7D:
        if (v & 0x80)
            trigNoise();
        io[o] &= 0x7F;
        break;
    case 0x83:
        if (v & 0x08)
            fifo[0] = Fifo();
        if (v & 0x80)
            fifo[1] = Fifo();
        io[o] &= 0x77;
        break;
    case 0x84:
        io[0x84] = v & 0x80;
        if ((old & 0x80) && !(v & 0x80))
        {
            memset(&io[0x60], 0, 0x22);
            sqr[0].on = sqr[1].on = wav.on = nse.on = false;
        }
        break;
    }
}
static void soundTimerOverflow(int t)
{
    if (!(io[0x84] & 0x80))
        return;
    for (int f = 0; f < 2; f++)
    {
        if (((io[0x83] >> (f ? 6 : 2)) & 1) != t)
            continue;
        Fifo &q = fifo[f];
        if (q.cnt > 0)
        {
            q.sample = q.buf[q.rd];
            q.rd = (q.rd + 1) & 31;
            q.cnt--;
        }
        if (q.cnt <= 16)
            dmaFifo(f);
    }
}

template <class P, class L, class S>
static void chanRun(Chan &c, int cyc, P period, L level, S advance)
{
    if (!c.on)
        return;
    int left = cyc, lv = level();
    while (left > 0)
    {
        if (c.timer <= 0)
        {
            c.timer = period();
            advance();
            lv = level();
        }
        int n = left < c.timer ? left : c.timer;
        c.acc += (double)lv * n;
        c.timer -= n;
        left -= n;
    }
}
static void psgAdvance(int cyc)
{
    for (int k = 0; k < 2; k++)
        chanRun(sqr[k], cyc, [k]
                { return (2048 - sqFreq(k)) * 16; }, [k]
                { return ((dutyTab[io[k ? 0x68 : 0x62] >> 6] >> sqr[k].pos) & 1) ? sqr[k].vol : 0; }, [k]
                { sqr[k].pos = (sqr[k].pos + 1) & 7; });
    chanRun(wav, cyc, []
            { return (2048 - (io16(0x74) & 0x7FF)) * 8; }, []
            { return waveLevel(); }, []
            { wav.pos = (wav.pos + 1) & ((io[0x70] & 0x20) ? 63 : 31); });
    chanRun(nse, cyc, []
            { return noisePeriod(); }, []
            { return (~lfsr & 1) ? nse.vol : 0; }, []
            { noiseStep(); });
    fsCyc += cyc;
    while (fsCyc >= 32768)
    {
        fsCyc -= 32768;
        fsStep = (fsStep + 1) & 7;
        if (!(fsStep & 1))
        {
            lenStep(sqr[0], io[0x65] & 0x40);
            lenStep(sqr[1], io[0x6D] & 0x40);
            lenStep(wav, io[0x75] & 0x40);
            lenStep(nse, io[0x7D] & 0x40);
        }
        if (fsStep == 2 || fsStep == 6)
            sweepStep();
        if (fsStep == 7)
        {
            envStep(sqr[0], io[0x63]);
            envStep(sqr[1], io[0x69]);
            envStep(nse, io[0x79]);
        }
    }
}

struct Hpf
{
    float x = 0, y = 0;
    float run(float in)
    {
        y = in - x + 0.998f * y;
        x = in;
        return y;
    }
};
static Hpf hpL, hpR;
static s16 toS16(float v)
{
    if (v > 1.f)
        v = 1.f;
    if (v < -1.f)
        v = -1.f;
    return (s16)(v * 32767.f);
}

static void mixSample()
{
    int cyc = psgCyc > 0 ? psgCyc : 1;
    psgCyc = 0;
    float pl = 0, pr = 0, dl = 0, dr = 0;
    if (io[0x84] & 0x80)
    {
        psgAdvance(cyc);
        float av[4] = {(float)(sqr[0].acc / cyc), (float)(sqr[1].acc / cyc), (float)(wav.acc / cyc), (float)(nse.acc / cyc)};
        sqr[0].acc = sqr[1].acc = wav.acc = nse.acc = 0;
        u16 cl = io16(0x80);
        float sl = 0, sr = 0;
        for (int k = 0; k < 4; k++)
        {
            if ((cl >> (8 + k)) & 1)
                sr += av[k];
            if ((cl >> (12 + k)) & 1)
                sl += av[k];
        }
        static const float ratio[4] = {0.25f, 0.5f, 1.0f, 1.0f};
        float g = ratio[io[0x82] & 3] / 512.0f;
        pl = sl * (((cl >> 4) & 7) + 1) * g;
        pr = sr * ((cl & 7) + 1) * g;
        u8 h = io[0x83];
        for (int f = 0; f < 2; f++)
        {
            float v = (float)fAcc[f] / cyc / 128.0f * (((io[0x82] >> (2 + f)) & 1) ? 1.0f : 0.5f);
            if ((h >> (f * 4)) & 1)
                dr += v;
            if ((h >> (f * 4 + 1)) & 1)
                dl += v;
        }
    }
    fAcc[0] = fAcc[1] = 0;
    float outL = hpL.run(pl + dl) * 0.8f, outR = hpR.run(pr + dr) * 0.8f;
    audioBuf.push_back(toS16(outL));
    audioBuf.push_back(toS16(outR));
}
static void soundTick(int cyc)
{
    if (!sndRate)
        return;
    psgCyc += cyc;
    fAcc[0] += fifo[0].sample * cyc;
    fAcc[1] += fifo[1].sample * cyc;
    sndAcc += (u64)cyc * (u64)sndRate;
    if (sndAcc >= 16777216ull)
    {
        sndAcc -= 16777216ull;
        mixSample();
    }
}

// ------------------------------------------------------------- Save (Flash / SRAM / EEPROM)
static bool isFlash, isEeprom, saveDirty;
static u8 flash[0x20000], sramBuf[0x8000], eepromBuf[0x2000];
static int fstate, fbank;
static bool fid, erasePending;

static u64 eepromBitBuf = 0;
static int eepromBitCnt = 0;
static u32 eepromAddr = 0;
static int eepromMode = 0;
static u64 eepromReadShift = 0;
static int eepromReadCnt = 0;

static u16 eepromRead(u32 a)
{
    if (eepromMode == 1)
    {
        u16 bit = (u16)((eepromReadShift >> 63) & 1);
        eepromReadShift <<= 1;
        eepromReadCnt--;
        if (eepromReadCnt <= 0)
            eepromMode = 0;
        return bit;
    }
    return 1;
}

static void eepromWrite(u32 a, u16 v)
{
    saveDirty = true;
    u32 bit = v & 1;
    eepromBitBuf = (eepromBitBuf << 1) | bit;
    eepromBitCnt++;

    if (eepromMode == 2)
    {
        if (eepromBitCnt == 64)
        {
            u32 addr = eepromAddr * 8;
            if (addr + 8 <= sizeof(eepromBuf))
            {
                for (int i = 7; i >= 0; i--)
                {
                    eepromBuf[addr + i] = (u8)(eepromBitBuf & 0xFF);
                    eepromBitBuf >>= 8;
                }
            }
            eepromMode = 0;
            eepromBitCnt = 0;
        }
        return;
    }

    if (eepromBitCnt == 9)
    {
        u32 cmd = eepromBitBuf >> 7;
        u32 addr = (eepromBitBuf >> 1) & 0x3F;
        if (cmd == 3)
        {
            eepromMode = 1;
            eepromAddr = addr;
            u32 bufAddr = eepromAddr * 8;
            eepromReadShift = 0;
            for (int i = 0; i < 8; i++)
            {
                eepromReadShift = (eepromReadShift << 8) | eepromBuf[bufAddr + i];
            }
            eepromReadCnt = 64;
            eepromBitCnt = 0;
        }
        else if (cmd == 2)
        {
            eepromMode = 2;
            eepromAddr = addr;
            eepromBitCnt = 0;
        }
    }
    else if (eepromBitCnt == 17)
    {
        u32 cmd = eepromBitBuf >> 15;
        u32 addr = (eepromBitBuf >> 1) & 0x3FFF;
        if (cmd == 3)
        {
            eepromMode = 1;
            eepromAddr = addr;
            u32 bufAddr = eepromAddr * 8;
            eepromReadShift = 0;
            for (int i = 0; i < 8; i++)
            {
                eepromReadShift = (eepromReadShift << 8) | eepromBuf[bufAddr + i];
            }
            eepromReadCnt = 64;
            eepromBitCnt = 0;
        }
        else if (cmd == 2)
        {
            eepromMode = 2;
            eepromAddr = addr;
            eepromBitCnt = 0;
        }
    }
}

static u8 saveRead(u32 a)
{
    if (!isFlash)
        return sramBuf[a & 0x7FFF];
    if (fid && a < 2)
        return a == 0 ? 0xC2 : 0x09;
    return flash[fbank * 0x10000 + (a & 0xFFFF)];
}
static void saveWrite(u32 a, u8 v)
{
    saveDirty = true;
    if (!isFlash)
    {
        sramBuf[a & 0x7FFF] = v;
        return;
    }
    if (fstate == 5)
    {
        flash[fbank * 0x10000 + (a & 0xFFFF)] &= v;
        fstate = 0;
        return;
    }
    if (fstate == 6)
    {
        if (a == 0)
            fbank = v & 1;
        fstate = 0;
        return;
    }
    if (fstate == 0)
    {
        if (a == 0x5555 && v == 0xAA)
            fstate = 1;
        else if (v == 0xF0)
            fid = false;
        return;
    }
    if (fstate == 1)
    {
        fstate = (a == 0x2AAA && v == 0x55) ? 2 : 0;
        return;
    }
    fstate = 0;
    if (a == 0x5555)
        switch (v)
        {
        case 0x90:
            fid = true;
            break;
        case 0xF0:
            fid = false;
            break;
        case 0x80:
            erasePending = true;
            break;
        case 0xA0:
            fstate = 5;
            break;
        case 0xB0:
            fstate = 6;
            break;
        case 0x10:
            if (erasePending)
                memset(flash, 0xFF, sizeof flash);
            erasePending = false;
            break;
        }
    else if (v == 0x30 && erasePending)
    {
        memset(&flash[fbank * 0x10000 + (a & 0xF000)], 0xFF, 0x1000);
        erasePending = false;
    }
}

// ================================================================== Memoria
static u8 ioRead8(u32 o)
{
    if (o >= 0x100 && o < 0x110 && !(o & 2))
        return tmr[(o - 0x100) >> 2].counter >> ((o & 1) * 8);
    if (o == 0x84)
        return (io[0x84] & 0x80) | sqr[0].on | (sqr[1].on << 1) | (wav.on << 2) | (nse.on << 3);
    if (o >= 0x90 && o < 0xA0)
        return waveRam[((io[0x70] >> 6) & 1) ^ 1][o - 0x90];
    return io[o];
}
static void ioWrite8(u32 o, u8 v);

static u8 *ptr(u32 a)
{
    switch (a >> 24)
    {
    case 0:
        return a < 0x4000 ? &bios[a] : nullptr;
    case 2:
        return &ewram[a & 0x3FFFF];
    case 3:
        return &iwram[a & 0x7FFF];
    case 5:
        return &pram[a & 0x3FF];
    case 6:
    {
        u32 o = a & 0x1FFFF;
        if (o >= 0x18000)
            o -= 0x8000;
        return &vram[o];
    }
    case 7:
        return &oam[a & 0x3FF];
    case 8:
    case 9:
    case 10:
    case 11:
    case 12:
        return &rom[a & 0x1FFFFFF];
    case 13:
        return isEeprom ? nullptr : &rom[a & 0x1FFFFFF];
    }
    return nullptr;
}
static u8 read8(u32 a)
{
    switch (a >> 24)
    {
    case 4:
        return (a & 0xFFFFFF) < 0x400 ? ioRead8(a & 0x3FF) : 0;
    case 13:
        if (isEeprom)
            return (u8)eepromRead(a);
        break;
    case 14:
    case 15:
        return saveRead(a & 0xFFFF);
    }
    u8 *p = ptr(a);
    return p ? *p : 0;
}
static u16 read16(u32 a)
{
    a &= ~1u;
    switch (a >> 24)
    {
    case 4:
    {
        u32 o = a & 0x3FF;
        return (a & 0xFFFFFF) < 0x400 ? (u16)(ioRead8(o) | ioRead8(o + 1) << 8) : 0;
    }
    case 13:
        if (isEeprom)
            return eepromRead(a);
        break;
    case 14:
    case 15:
        return saveRead(a & 0xFFFF) * 0x0101;
    }
    u8 *p = ptr(a);
    u16 v = 0;
    if (p)
        memcpy(&v, p, 2);
    return v;
}
static u32 read32(u32 a)
{
    a &= ~3u;
    switch (a >> 24)
    {
    case 4:
    {
        u32 o = a & 0x3FF;
        if ((a & 0xFFFFFF) >= 0x400)
            return 0;
        return ioRead8(o) | ioRead8(o + 1) << 8 | ioRead8(o + 2) << 16 | (u32)ioRead8(o + 3) << 24;
    }
    case 13:
        if (isEeprom)
            return eepromRead(a);
        break;
    case 14:
    case 15:
        return saveRead(a & 0xFFFF) * 0x01010101u;
    }
    u8 *p = ptr(a);
    u32 v = 0;
    if (p)
        memcpy(&v, p, 4);
    return v;
}
static void write8(u32 a, u8 v)
{
    switch (a >> 24)
    {
    case 2:
        ewram[a & 0x3FFFF] = v;
        break;
    case 3:
        iwram[a & 0x7FFF] = v;
        break;
    case 4:
        if ((a & 0xFFFFFF) < 0x400)
            ioWrite8(a & 0x3FF, v);
        break;
    case 5:
    {
        u32 o = a & 0x3FE;
        pram[o] = pram[o + 1] = v;
        break;
    }
    case 6:
    {
        u32 o = a & 0x1FFFF;
        if (o >= 0x18000)
            o -= 0x8000;
        if (o < ((io[0] & 7) >= 3 ? 0x14000u : 0x10000u))
        {
            o &= ~1u;
            vram[o] = vram[o + 1] = v;
        }
        break;
    }
    case 13:
        if (isEeprom)
        {
            eepromWrite(a, v);
            return;
        }
        break;
    case 14:
    case 15:
        saveWrite(a & 0xFFFF, v);
        break;
    }
}
static void write16(u32 a, u16 v)
{
    a &= ~1u;
    switch (a >> 24)
    {
    case 4:
        if ((a & 0xFFFFFF) < 0x400)
        {
            u32 o = a & 0x3FF;
            ioWrite8(o, v & 0xFF);
            ioWrite8(o + 1, v >> 8);
        }
        break;
    case 13:
        if (isEeprom)
        {
            eepromWrite(a, v);
            return;
        }
        break;
    case 14:
    case 15:
        saveWrite(a & 0xFFFF, (u8)v);
        break;
    case 2:
    case 3:
    case 5:
    case 6:
    case 7:
        memcpy(ptr(a), &v, 2);
        break;
    }
}
static void write32(u32 a, u32 v)
{
    a &= ~3u;
    switch (a >> 24)
    {
    case 4:
        if ((a & 0xFFFFFF) < 0x400)
        {
            u32 o = a & 0x3FF;
            for (int i = 0; i < 4; i++)
                ioWrite8(o + i, v >> (8 * i));
        }
        break;
    case 13:
        if (isEeprom)
        {
            eepromWrite(a, v);
            return;
        }
        break;
    case 14:
    case 15:
        saveWrite(a & 0xFFFF, (u8)v);
        break;
    case 2:
    case 3:
    case 5:
    case 6:
    case 7:
        memcpy(ptr(a), &v, 4);
        break;
    }
}
static u32 ldr(u32 a)
{
    u32 v = read32(a);
    int s = (a & 3) * 8;
    return s ? (v >> s) | (v << (32 - s)) : v;
}

// ==================================================================== DMA
static void dmaRun(int ch)
{
    Dma &d = dma[ch];
    u32 b = 0xB0 + ch * 12;
    u16 ctl = io16(b + 10);
    bool w32 = ctl & 0x400;
    int sc = (ctl >> 7) & 3, dc = (ctl >> 5) & 3, step = w32 ? 4 : 2;
    u32 s = d.src, t = d.dst;
    for (u32 i = 0; i < d.cnt; i++)
    {
        if (w32)
            write32(t, read32(s));
        else
            write16(t, read16(s));
        s += sc == 2 ? 0 : sc == 1 ? -step
                                   : step;
        t += dc == 2 ? 0 : dc == 1 ? -step
                                   : step;
    }
    d.src = s;
    d.dst = t;
    int timing = (ctl >> 12) & 3;
    if (ctl & 0x4000)
        irq(0x100 << ch);
    if ((ctl & 0x200) && timing)
    {
        d.cnt = d.n;
        if (dc == 3)
            d.dst = io32(b + 4) & (ch == 3 ? 0x0FFFFFFF : 0x07FFFFFF);
    }
    else
    {
        d.active = false;
        io[b + 11] &= 0x7F;
    }
}
static void dmaEnable(int ch)
{
    Dma &d = dma[ch];
    u32 b = 0xB0 + ch * 12;
    d.src = io32(b) & (ch == 0 ? 0x07FFFFFF : 0x0FFFFFFF);
    d.dst = io32(b + 4) & (ch == 3 ? 0x0FFFFFFF : 0x07FFFFFF);
    u32 n = io16(b + 8);
    if (ch < 3)
        n &= 0x3FFF;
    if (!n)
        n = ch == 3 ? 0x10000 : 0x4000;
    d.n = d.cnt = n;
    d.active = true;
    if (((io16(b + 10) >> 12) & 3) == 0)
        dmaRun(ch);
}
static void dmaTrigger(int timing)
{
    for (int ch = 0; ch < 4; ch++)
        if (dma[ch].active && ((io16(0xB0 + ch * 12 + 10) >> 12) & 3) == timing)
            dmaRun(ch);
}
static void dmaFifo(int f)
{
    for (int ch = 1; ch <= 2; ch++)
    {
        Dma &d = dma[ch];
        u16 ctl = io16(0xB0 + ch * 12 + 10);
        if (!d.active || ((ctl >> 12) & 3) != 3 || d.dst != 0x040000A0u + 4u * f)
            continue;
        int sc = (ctl >> 7) & 3;
        for (int i = 0; i < 4; i++)
        {
            write32(d.dst, read32(d.src));
            d.src += sc == 2 ? 0 : sc == 1 ? -4
                                           : 4;
        }
        return;
    }
}

// ================================================================== Timers
static void timerInc(int i)
{
    if (++tmr[i].counter > 0xFFFF)
    {
        tmr[i].counter = io16(0x100 + 4 * i);
        if (i < 2)
            soundTimerOverflow(i);
        if (io[0x102 + 4 * i] & 0x40)
            irq(0x08 << i);
        if (i < 3 && (io[0x106 + 4 * i] & 0x84) == 0x84)
            timerInc(i + 1);
    }
}
static void timersTick(int cyc)
{
    static const int shiftTab[4] = {0, 6, 8, 10};
    for (int i = 0; i < 4; i++)
    {
        u8 ctl = io[0x102 + 4 * i];
        if (!(ctl & 0x80) || (i > 0 && (ctl & 4)))
            continue;
        int sh = shiftTab[ctl & 3];
        tmr[i].acc += cyc;
        while (tmr[i].acc >= (1u << sh))
        {
            tmr[i].acc -= 1u << sh;
            timerInc(i);
        }
    }
}

// ============================================================ Escrita de I/O
static void ioWrite8(u32 o, u8 v)
{
    if (o >= 0xA0 && o < 0xA8)
    {
        fifoPush((o - 0xA0) >> 2, v);
        return;
    }
    if (o >= 0x90 && o < 0xA0)
    {
        waveRam[((io[0x70] >> 6) & 1) ^ 1][o - 0x90] = v;
        return;
    }
    switch (o)
    {
    case 0x04:
        io[4] = (io[4] & 7) | (v & 0xF8);
        return;
    case 0x06:
    case 0x07:
    case 0x130:
    case 0x131:
        return;
    case 0x202:
    case 0x203:
        io[o] &= ~v;
        return;
    case 0x301:
        halted = true;
        return;
    }
    u8 old = io[o];
    io[o] = v;
    if (o >= 0x60 && o < 0x88)
        soundWrite(o, v, old);
    if ((o >= 0x28 && o < 0x30) || (o >= 0x38 && o < 0x40))
        refDirty[o >= 0x38] = true;
    if (o >= 0xB0 && o < 0xE0)
    {
        u32 ch = (o - 0xB0) / 12;
        if ((o - 0xB0) % 12 == 11)
        {
            if (!(old & 0x80) && (v & 0x80))
                dmaEnable(ch);
            else if (!(v & 0x80))
                dma[ch].active = false;
        }
    }
    else if (o >= 0x100 && o < 0x110 && (o & 3) == 2)
    {
        u32 t = (o - 0x100) >> 2;
        if (!(old & 0x80) && (v & 0x80))
        {
            tmr[t].counter = io16(0x100 + 4 * t);
            tmr[t].acc = 0;
        }
    }
}

// ===================================================================== CPU
static u32 R(int n) { return n == 15 ? r[15] + (T ? 4 : 8) : r[n]; }
static void W(int n, u32 v)
{
    if (n == 15)
    {
        r[15] = v & (T ? ~1u : ~3u);
        branched = true;
    }
    else
        r[n] = v;
}
static void bx(u32 v)
{
    T = v & 1;
    r[15] = v & (T ? ~1u : ~3u);
    branched = true;
}
static void nz(u32 v)
{
    N = v >> 31;
    Z = (v == 0);
}

static int bankOf(u32 m)
{
    switch (m & 0x1F)
    {
    case 0x11:
        return 1;
    case 0x12:
        return 2;
    case 0x13:
        return 3;
    case 0x17:
        return 4;
    case 0x1B:
        return 5;
    }
    return 0;
}
static void setMode(u32 m)
{
    int o = bankOf(mode), n = bankOf(m);
    if (o != n)
    {
        bankSp[o] = r[13];
        bankLr[o] = r[14];
        r[13] = bankSp[n];
        r[14] = bankLr[n];
    }
    mode = m & 0x1F;
}
static u32 getCPSR() { return (u32)N << 31 | (u32)Z << 30 | (u32)C << 29 | (u32)V << 28 | (u32)Ibit << 7 | (u32)Fbit << 6 | (u32)T << 5 | mode; }
static void setCPSR(u32 v, u32 mask)
{
    if (mask & 0xFF000000)
    {
        N = v >> 31 & 1;
        Z = v >> 30 & 1;
        C = v >> 29 & 1;
        V = v >> 28 & 1;
    }
    if ((mask & 0xFF) && mode != 0x10)
    {
        Ibit = v >> 7 & 1;
        Fbit = v >> 6 & 1;
        T = v >> 5 & 1;
        setMode(v & 0x1F);
    }
}
static u32 &curSpsr() { return spsr[bankOf(mode)]; }

static u32 addc(u32 a, u32 b, u32 cin, bool S)
{
    u64 t = (u64)a + b + cin;
    u32 res = (u32)t;
    if (S)
    {
        C = t >> 32;
        V = ((~(a ^ b) & (a ^ res)) >> 31) & 1;
    }
    return res;
}
static u32 subc(u32 a, u32 b, u32 cin, bool S) { return addc(a, ~b, cin, S); }

static bool cond(u32 c)
{
    switch (c)
    {
    case 0:
        return Z;
    case 1:
        return !Z;
    case 2:
        return C;
    case 3:
        return !C;
    case 4:
        return N;
    case 5:
        return !N;
    case 6:
        return V;
    case 7:
        return !V;
    case 8:
        return C && !Z;
    case 9:
        return !C || Z;
    case 10:
        return N == V;
    case 11:
        return N != V;
    case 12:
        return !Z && N == V;
    case 13:
        return Z || N != V;
    }
    return true;
}

static u32 shift(u32 v, int type, u32 amt, bool imm, bool &c)
{
    switch (type)
    {
    case 0:
        if (!amt)
            break;
        if (amt < 32)
        {
            c = (v >> (32 - amt)) & 1;
            v <<= amt;
        }
        else if (amt == 32)
        {
            c = v & 1;
            v = 0;
        }
        else
        {
            c = 0;
            v = 0;
        }
        break;
    case 1:
        if (imm && !amt)
            amt = 32;
        if (!amt)
            break;
        if (amt < 32)
        {
            c = (v >> (amt - 1)) & 1;
            v >>= amt;
        }
        else if (amt == 32)
        {
            c = v >> 31;
            v = 0;
        }
        else
        {
            c = 0;
            v = 0;
        }
        break;
    case 2:
        if (imm && !amt)
            amt = 32;
        if (!amt)
            break;
        if (amt < 32)
        {
            c = ((s32)v >> (amt - 1)) & 1;
            v = (u32)((s32)v >> amt);
        }
        else
        {
            c = v >> 31;
            v = (u32)((s32)v >> 31);
        }
        break;
    case 3:
        if (imm && !amt)
        {
            bool nc = v & 1;
            v = (v >> 1) | ((u32)c << 31);
            c = nc;
            break;
        }
        if (!amt)
            break;
        amt &= 31;
        if (!amt)
            c = v >> 31;
        else
        {
            c = (v >> (amt - 1)) & 1;
            v = (v >> amt) | (v << (32 - amt));
        }
        break;
    }
    return v;
}

static void unk(u32 op)
{
    static int n = 0;
    if (n++ < 10)
        fprintf(stderr, "instrucao nao suportada: %08X em %08X\n", op, r[15]);
}

// ----------------------------------------------------------- BIOS (HLE) / SWI
static void writeOut(u32 dst, const std::vector<u8> &out, bool half)
{
    if (half)
    {
        for (size_t i = 0; i < out.size(); i += 2)
            write16(dst + i, out[i] | (i + 1 < out.size() ? out[i + 1] << 8 : 0));
    }
    else
        for (size_t i = 0; i < out.size(); i++)
            write8(dst + i, out[i]);
}
static void lz77(bool half)
{
    u32 src = r[0], dst = r[1], hdr = read32(src);
    u32 size = hdr >> 8;
    src += 4;
    std::vector<u8> out;
    out.reserve(size);
    while (out.size() < size)
    {
        u8 flags = read8(src++);
        for (int i = 0; i < 8 && out.size() < size; i++, flags <<= 1)
        {
            if (flags & 0x80)
            {
                u8 b1 = read8(src++), b2 = read8(src++);
                u32 len = (b1 >> 4) + 3, disp = ((b1 & 15) << 8 | b2) + 1;
                for (u32 k = 0; k < len && out.size() < size; k++)
                    out.push_back(disp <= out.size() ? out[out.size() - disp] : 0);
            }
            else
                out.push_back(read8(src++));
        }
    }
    writeOut(dst, out, half);
}
static void rl(bool half)
{
    u32 src = r[0], dst = r[1], size = read32(src) >> 8;
    src += 4;
    std::vector<u8> out;
    out.reserve(size);
    while (out.size() < size)
    {
        u8 f = read8(src++);
        if (f & 0x80)
        {
            u32 len = (f & 0x7F) + 3;
            u8 d = read8(src++);
            while (len-- && out.size() < size)
                out.push_back(d);
        }
        else
        {
            u32 len = (f & 0x7F) + 1;
            while (len-- && out.size() < size)
                out.push_back(read8(src++));
        }
    }
    writeOut(dst, out, half);
}
static void huffman()
{
    u32 src = r[0], dst = r[1], hdr = read32(src);
    u32 size = hdr >> 8;
    int dbits = hdr & 15;
    u32 tree = src + 4, data = tree + (read8(tree) + 1) * 2, cur = tree + 1, acc = 0, accBits = 0, written = 0;
    while (written < size)
    {
        u32 word = read32(data);
        data += 4;
        for (int i = 31; i >= 0 && written < size; i--)
        {
            int bit = (word >> i) & 1;
            u8 nb = read8(cur);
            u32 next = (cur & ~1u) + (nb & 0x3F) * 2 + 2 + bit;
            if (nb & (bit ? 0x40 : 0x80))
            {
                acc |= (u32)read8(next) << accBits;
                accBits += dbits;
                cur = tree + 1;
                if (accBits >= 32)
                {
                    write32(dst + written, acc);
                    written += 4;
                    acc = accBits = 0;
                }
            }
            else
                cur = next;
        }
    }
}
static void cpuSet(bool fast)
{
    u32 src = r[0], dst = r[1], ctl = r[2], n = ctl & 0x1FFFFF;
    bool fill = ctl >> 24 & 1, w32 = fast || (ctl >> 26 & 1);
    if (fast)
        n = (n + 7) & ~7u;
    for (u32 i = 0; i < n; i++)
    {
        if (w32)
            write32(dst, read32(src));
        else
            write16(dst, read16(src));
        if (!fill)
            src += w32 ? 4 : 2;
        dst += w32 ? 4 : 2;
    }
}
static int arctan(int t)
{
    int a = -((t * t) >> 14), b = ((0xA9 * a) >> 14) + 0x390;
    b = ((b * a) >> 14) + 0x91C;
    b = ((b * a) >> 14) + 0xFB6;
    b = ((b * a) >> 14) + 0x16AA;
    b = ((b * a) >> 14) + 0x2081;
    b = ((b * a) >> 14) + 0x3651;
    b = ((b * a) >> 14) + 0xA2F9;
    return (t * b) >> 16;
}
static int arctan2(int x, int y)
{
    if (!y)
        return x >= 0 ? 0 : 0x8000;
    if (!x)
        return y >= 0 ? 0x4000 : 0xC000;
    if (y >= 0)
    {
        if (x >= 0)
        {
            if (x >= y)
                return arctan((y << 14) / x);
        }
        else if (-x >= y)
            return arctan((y << 14) / x) + 0x8000;
        return 0x4000 - arctan((x << 14) / y);
    }
    if (x <= 0)
    {
        if (-x > -y)
            return arctan((y << 14) / x) + 0x8000;
    }
    else if (x >= -y)
        return arctan((y << 14) / x) + 0x10000;
    return 0xC000 - arctan((x << 14) / y);
}
static void softReset()
{
    u8 flag = iwram[0x7FFA];
    memset(&iwram[0x7E00], 0, 0x200);
    setMode(0x13);
    for (int i = 0; i < 13; i++)
        r[i] = 0;
    r[13] = 0x03007FE0;
    r[14] = 0;
    bankSp[2] = 0x03007FA0;
    bankSp[3] = 0x03007FE0;
    bankLr[2] = bankLr[3] = 0;
    Ibit = Fbit = true;
    T = false;
    halted = intrWait = false;
    r[15] = flag ? 0x02000000 : 0x08000000;
    branched = true;
}
static void swi(u32 n)
{
    switch (n)
    {
    case 0x00:
        softReset();
        break;
    case 0x01:
    {
        u32 f = r[0];
        if (f & 1)
            memset(ewram, 0, sizeof ewram);
        if (f & 2)
            memset(iwram, 0, 0x7E00);
        if (f & 4)
            memset(pram, 0, sizeof pram);
        if (f & 8)
            memset(vram, 0, sizeof vram);
        if (f & 16)
            memset(oam, 0, sizeof oam);
        if (f & 0x40)
        {
            memset(&io[0x60], 0, 0x30);
            io[0x89] = 0x02;
            soundReset();
        }
        if (f & 0x80)
        {
            memset(io, 0, 0x60);
            io[0] = 0x80;
        }
        break;
    }
    case 0x02:
    case 0x03:
        halted = true;
        break;
    case 0x04:
    case 0x05:
    {
        u16 mask = n == 5 ? 1 : (u16)r[1];
        u32 discard = n == 5 ? 1 : r[0];
        if (discard)
            write16(0x03007FF8, read16(0x03007FF8) & ~mask);
        io[0x208] |= 1;
        intrWait = true;
        intrMask = mask;
        break;
    }
    case 0x06:
    case 0x07:
    {
        s32 a = (s32)r[n == 7], b = (s32)r[n == 6];
        if (!b)
        {
            r[0] = a < 0 ? -1 : 1;
            r[1] = a;
            r[3] = 1;
        }
        else if (a == INT32_MIN && b == -1)
        {
            r[0] = 0x80000000;
            r[1] = 0;
            r[3] = 0x80000000;
        }
        else
        {
            r[0] = (u32)(a / b);
            r[1] = (u32)(a % b);
            r[3] = (u32)abs((s32)r[0]);
        }
        break;
    }
    case 0x08:
    {
        u32 x = (u32)sqrt((double)r[0]);
        while ((u64)x * x > r[0])
            x--;
        while ((u64)(x + 1) * (x + 1) <= r[0])
            x++;
        r[0] = x;
        break;
    }
    case 0x09:
        r[0] = (u32)arctan((s32)r[0]);
        break;
    case 0x0A:
        r[0] = (u16)arctan2((s32)r[0], (s32)r[1]);
        break;
    case 0x0B:
        cpuSet(false);
        break;
    case 0x0C:
        cpuSet(true);
        break;
    case 0x0D:
        r[0] = 0xBAAE187F;
        break;
    case 0x0E:
    {
        u32 src = r[0], dst = r[1];
        for (u32 i = 0; i < r[2]; i++, src += 20, dst += 16)
        {
            double ox = (s32)read32(src), oy = (s32)read32(src + 4);
            int cx = (s16)read16(src + 8), cy = (s16)read16(src + 10);
            double sx = (s16)read16(src + 12), sy = (s16)read16(src + 14);
            double th = (read16(src + 16) >> 8) * 2 * 3.14159265358979323846 / 256, co = cos(th), si = sin(th);
            int pa = (int)(sx * co), pb = (int)(-sx * si), pc = (int)(sy * si), pd = (int)(sy * co);
            write16(dst, pa);
            write16(dst + 2, pb);
            write16(dst + 4, pc);
            write16(dst + 6, pd);
            write32(dst + 8, (u32)(ox - (pa * cx + pb * cy)));
            write32(dst + 12, (u32)(oy - (pc * cx + pd * cy)));
        }
        break;
    }
    case 0x0F:
    {
        u32 src = r[0], dst = r[1], off = r[3];
        for (u32 i = 0; i < r[2]; i++, src += 8)
        {
            double sx = (s16)read16(src), sy = (s16)read16(src + 2);
            double th = (read16(src + 4) >> 8) * 2 * 3.14159265358979323846 / 256, co = cos(th), si = sin(th);
            write16(dst, (u16)(int)(sx * co));
            dst += off;
            write16(dst, (u16)(int)(-sx * si));
            dst += off;
            write16(dst, (u16)(int)(sy * si));
            dst += off;
            write16(dst, (u16)(int)(sy * co));
            dst += off;
        }
        break;
    }
    case 0x10:
    {
        u32 src = r[0], dst = r[1], info = r[2];
        u16 len = read16(info);
        u8 sb = read8(info + 2), db = read8(info + 3);
        u32 off = read32(info + 4), base = off & 0x7FFFFFFF;
        bool zero = off >> 31;
        u32 acc = 0, accBits = 0;
        for (u32 i = 0; i < len; i++)
        {
            u8 b = read8(src++);
            for (u32 k = 0; k < 8; k += sb)
            {
                u32 v = (b >> k) & ((1u << sb) - 1);
                if (v || zero)
                    v += base;
                acc |= v << accBits;
                accBits += db;
                if (accBits >= 32)
                {
                    write32(dst, acc);
                    dst += 4;
                    acc = accBits = 0;
                }
            }
        }
        break;
    }
    case 0x11:
        lz77(false);
        break;
    case 0x12:
        lz77(true);
        break;
    case 0x13:
        huffman();
        break;
    case 0x14:
        rl(false);
        break;
    case 0x15:
        rl(true);
        break;
    case 0x1F:
        r[0] = (u32)(read32(r[0] + 4) / pow(2.0, (180.0 - (s32)r[1] - (s32)r[2] / 256.0) / 12.0));
        break;
    default:
    {
        static int c = 0;
        if (c++ < 5)
            fprintf(stderr, "SWI %02X ignorada\n", n);
    }
    }
}

// ------------------------------------------------------------------ Modo ARM
static void dataProc(u32 op)
{
    int opc = (op >> 21) & 15, rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    bool S = (op >> 20) & 1, c = C;
    u32 b;
    if (op & (1u << 25))
    {
        int rot = ((op >> 8) & 15) * 2;
        b = op & 0xFF;
        if (rot)
        {
            b = (b >> rot) | (b << (32 - rot));
            c = b >> 31;
        }
    }
    else
    {
        u32 v = R(op & 15);
        int t = (op >> 5) & 3;
        if (op & 16)
            b = shift(v, t, R((op >> 8) & 15) & 0xFF, false, c);
        else
            b = shift(v, t, (op >> 7) & 31, true, c);
    }
    u32 a = R(rn), res;
    bool arith = false, wr = true;
    switch (opc)
    {
    case 0:
        res = a & b;
        break;
    case 1:
        res = a ^ b;
        break;
    case 2:
        res = subc(a, b, 1, S);
        arith = true;
        break;
    case 3:
        res = subc(b, a, 1, S);
        arith = true;
        break;
    case 4:
        res = addc(a, b, 0, S);
        arith = true;
        break;
    case 5:
        res = addc(a, b, C, S);
        arith = true;
        break;
    case 6:
        res = subc(a, b, C, S);
        arith = true;
        break;
    case 7:
        res = subc(b, a, C, S);
        arith = true;
        break;
    case 8:
        res = a & b;
        wr = false;
        break;
    case 9:
        res = a ^ b;
        wr = false;
        break;
    case 10:
        res = subc(a, b, 1, true);
        wr = false;
        arith = true;
        break;
    case 11:
        res = addc(a, b, 0, true);
        wr = false;
        arith = true;
        break;
    case 12:
        res = a | b;
        break;
    case 13:
        res = b;
        break;
    case 14:
        res = a & ~b;
        break;
    default:
        res = ~b;
        break;
    }
    if (S && rd != 15)
    {
        if (!arith)
            C = c;
        nz(res);
    }
    if (!wr)
        return;
    if (rd == 15)
    {
        if (S)
            setCPSR(curSpsr(), 0xFFFFFFFF);
        r[15] = res & (T ? ~1u : ~3u);
        branched = true;
    }
    else
        r[rd] = res;
}

static void sdt(u32 op)
{
    bool I = op >> 25 & 1, P = op >> 24 & 1, U = op >> 23 & 1, B = op >> 22 & 1, Wb = op >> 21 & 1, L = op >> 20 & 1;
    int rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    u32 off;
    bool dummy = C;
    if (I)
        off = shift(R(op & 15), (op >> 5) & 3, (op >> 7) & 31, true, dummy);
    else
        off = op & 0xFFF;
    u32 base = R(rn), nb = U ? base + off : base - off, ea = P ? nb : base;
    if (L)
    {
        u32 v = B ? read8(ea) : ldr(ea);
        if (!P || Wb)
            r[rn] = nb;
        W(rd, v);
    }
    else
    {
        u32 v = R(rd) + (rd == 15 ? 4 : 0);
        if (B)
            write8(ea, (u8)v);
        else
            write32(ea, v);
        if (!P || Wb)
            r[rn] = nb;
    }
}

static void halfword(u32 op)
{
    bool P = op >> 24 & 1, U = op >> 23 & 1, I = op >> 22 & 1, Wb = op >> 21 & 1, L = op >> 20 & 1;
    int rn = (op >> 16) & 15, rd = (op >> 12) & 15, sh = (op >> 5) & 3;
    u32 off = I ? (((op >> 4) & 0xF0) | (op & 15)) : R(op & 15);
    u32 base = R(rn), nb = U ? base + off : base - off, ea = P ? nb : base;
    if (L)
    {
        u32 v = sh == 1 ? read16(ea) : sh == 2 ? (u32)(s32)(s8)read8(ea)
                                               : (u32)(s32)(s16)read16(ea);
        if (!P || Wb)
            r[rn] = nb;
        W(rd, v);
    }
    else
    {
        write16(ea, (u16)R(rd));
        if (!P || Wb)
            r[rn] = nb;
    }
}

static void block(u32 op)
{
    bool P = op >> 24 & 1, U = op >> 23 & 1, Sb = op >> 22 & 1, Wb = op >> 21 & 1, L = op >> 20 & 1;
    int rn = (op >> 16) & 15;
    u32 list = op & 0xFFFF;
    int n = 0;
    for (int i = 0; i < 16; i++)
        n += (list >> i) & 1;
    u32 base = R(rn), nb = U ? base + 4 * n : base - 4 * n;
    u32 a = U ? (P ? base + 4 : base) : (P ? base - 4 * n : base - 4 * n + 4);
    if (L && Wb)
        r[rn] = nb;
    for (int i = 0; i < 16; i++)
        if ((list >> i) & 1)
        {
            if (L)
                W(i, read32(a));
            else
                write32(a, R(i) + (i == 15 ? 4 : 0));
            a += 4;
        }
    if (!L && Wb)
        r[rn] = nb;
    if (L && Sb && (list & 0x8000))
    {
        setCPSR(curSpsr(), 0xFFFFFFFF);
        r[15] &= T ? ~1u : ~3u;
    }
}

static void arm(u32 op)
{
    if (!cond(op >> 28))
        return;
    if ((op & 0x0FFFFFF0) == 0x012FFF10)
    {
        bx(R(op & 15));
    }
    else if ((op & 0x0FC000F0) == 0x00000090)
    {
        int rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
        u32 res = R(rm) * R(rs);
        if (op & (1u << 21))
            res += R(rn);
        r[rd] = res;
        if (op & (1u << 20))
            nz(res);
    }
    else if ((op & 0x0F8000F0) == 0x00800090)
    {
        bool sg = op >> 22 & 1, acc = op >> 21 & 1, S = op >> 20 & 1;
        int hi = (op >> 16) & 15, lo = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
        u64 res = sg ? (u64)((s64)(s32)R(rm) * (s64)(s32)R(rs)) : (u64)R(rm) * R(rs);
        if (acc)
            res += ((u64)r[hi] << 32) | r[lo];
        r[lo] = (u32)res;
        r[hi] = (u32)(res >> 32);
        if (S)
        {
            N = res >> 63;
            Z = (res == 0);
        }
    }
    else if ((op & 0x0FB00FF0) == 0x01000090)
    {
        u32 addr = R((op >> 16) & 15), rm = R(op & 15), tmp;
        if (op & (1u << 22))
        {
            tmp = read8(addr);
            write8(addr, (u8)rm);
        }
        else
        {
            tmp = ldr(addr);
            write32(addr, rm);
        }
        r[(op >> 12) & 15] = tmp;
    }
    else if ((op & 0x0E000090) == 0x00000090 && (op & 0x60))
        halfword(op);
    else if ((op & 0x0C000000) == 0)
    {
        if (((op >> 23) & 3) == 2 && !((op >> 20) & 1))
        {
            bool useSpsr = op >> 22 & 1;
            if (!(op >> 21 & 1))
                r[(op >> 12) & 15] = useSpsr ? curSpsr() : getCPSR();
            else
            {
                u32 v, mask = ((op >> 19 & 1) ? 0xFF000000u : 0) | ((op >> 16 & 1) ? 0xFFu : 0);
                if (op & (1u << 25))
                {
                    int rot = ((op >> 8) & 15) * 2;
                    v = op & 0xFF;
                    if (rot)
                        v = (v >> rot) | (v << (32 - rot));
                }
                else
                    v = R(op & 15);
                if (useSpsr)
                {
                    u32 &s = curSpsr();
                    s = (s & ~mask) | (v & mask);
                }
                else
                    setCPSR(v, mask);
            }
        }
        else
            dataProc(op);
    }
    else if ((op & 0x0C000000) == 0x04000000)
        sdt(op);
    else if ((op & 0x0E000000) == 0x08000000)
        block(op);
    else if ((op & 0x0E000000) == 0x0A000000)
    {
        s32 off = (s32)(op << 8) >> 6;
        if (op & (1u << 24))
            r[14] = r[15] + 4;
        W(15, r[15] + 8 + off);
    }
    else if ((op & 0x0F000000) == 0x0F000000)
        swi((op >> 16) & 0xFF);
    else
        unk(op);
}

// ----------------------------------------------------------------- Modo Thumb
static void thumb(u16 op)
{
    switch (op >> 12)
    {
    case 0:
    case 1:
    {
        int rd = op & 7, rs = (op >> 3) & 7;
        if (((op >> 11) & 3) == 3)
        {
            u32 b = (op >> 10 & 1) ? (u32)((op >> 6) & 7) : r[(op >> 6) & 7];
            u32 res = (op >> 9 & 1) ? subc(r[rs], b, 1, true) : addc(r[rs], b, 0, true);
            r[rd] = res;
            nz(res);
        }
        else
        {
            bool c = C;
            u32 res = shift(r[rs], (op >> 11) & 3, (op >> 6) & 31, true, c);
            C = c;
            r[rd] = res;
            nz(res);
        }
        break;
    }
    case 2:
    case 3:
    {
        int rd = (op >> 8) & 7;
        u32 imm = op & 0xFF, res;
        switch ((op >> 11) & 3)
        {
        case 0:
            r[rd] = imm;
            nz(imm);
            break;
        case 1:
            nz(subc(r[rd], imm, 1, true));
            break;
        case 2:
            res = addc(r[rd], imm, 0, true);
            r[rd] = res;
            nz(res);
            break;
        case 3:
            res = subc(r[rd], imm, 1, true);
            r[rd] = res;
            nz(res);
            break;
        }
        break;
    }
    case 4:
        if (op >> 11 & 1)
        {
            r[(op >> 8) & 7] = read32(((r[15] + 4) & ~3u) + (op & 0xFF) * 4);
        }
        else if (op >> 10 & 1)
        {
            int rd = (op & 7) | ((op >> 4) & 8), rs = (op >> 3) & 15;
            u32 v = R(rs);
            switch ((op >> 8) & 3)
            {
            case 0:
                W(rd, R(rd) + v);
                break;
            case 1:
                nz(subc(R(rd), v, 1, true));
                break;
            case 2:
                W(rd, v);
                break;
            case 3:
                bx(v);
                break;
            }
        }
        else
        {
            int rd = op & 7, rs = (op >> 3) & 7;
            u32 a = r[rd], b = r[rs], res;
            bool c = C, wr = true;
            switch ((op >> 6) & 15)
            {
            case 0:
                res = a & b;
                break;
            case 1:
                res = a ^ b;
                break;
            case 2:
                res = shift(a, 0, b & 0xFF, false, c);
                C = c;
                break;
            case 3:
                res = shift(a, 1, b & 0xFF, false, c);
                C = c;
                break;
            case 4:
                res = shift(a, 2, b & 0xFF, false, c);
                C = c;
                break;
            case 5:
                res = addc(a, b, C, true);
                break;
            case 6:
                res = subc(a, b, C, true);
                break;
            case 7:
                res = shift(a, 3, b & 0xFF, false, c);
                C = c;
                break;
            case 8:
                res = a & b;
                wr = false;
                break;
            case 9:
                res = subc(0, b, 1, true);
                break;
            case 10:
                res = subc(a, b, 1, true);
                wr = false;
                break;
            case 11:
                res = addc(a, b, 0, true);
                wr = false;
                break;
            case 12:
                res = a | b;
                break;
            case 13:
                res = a * b;
                break;
            case 14:
                res = a & ~b;
                break;
            default:
                res = ~b;
                break;
            }
            nz(res);
            if (wr)
                r[rd] = res;
        }
        break;
    case 5:
    {
        int rd = op & 7;
        u32 ea = r[(op >> 3) & 7] + r[(op >> 6) & 7];
        if (!(op >> 9 & 1))
        {
            bool L = op >> 11 & 1, B = op >> 10 & 1;
            if (L)
                r[rd] = B ? read8(ea) : ldr(ea);
            else if (B)
                write8(ea, (u8)r[rd]);
            else
                write32(ea, r[rd]);
        }
        else
            switch ((op >> 10) & 3)
            {
            case 0:
                write16(ea, (u16)r[rd]);
                break;
            case 1:
                r[rd] = (u32)(s32)(s8)read8(ea);
                break;
            case 2:
                r[rd] = read16(ea);
                break;
            case 3:
                r[rd] = (u32)(s32)(s16)read16(ea);
                break;
            }
        break;
    }
    case 6:
    case 7:
    {
        bool B = op >> 12 & 1, L = op >> 11 & 1;
        int rd = op & 7;
        u32 imm = (op >> 6) & 31;
        u32 ea = r[(op >> 3) & 7] + (B ? imm : imm * 4);
        if (L)
            r[rd] = B ? read8(ea) : ldr(ea);
        else if (B)
            write8(ea, (u8)r[rd]);
        else
            write32(ea, r[rd]);
        break;
    }
    case 8:
    {
        int rd = op & 7;
        u32 ea = r[(op >> 3) & 7] + ((op >> 6) & 31) * 2;
        if (op >> 11 & 1)
            r[rd] = read16(ea);
        else
            write16(ea, (u16)r[rd]);
        break;
    }
    case 9:
    {
        int rd = (op >> 8) & 7;
        u32 ea = r[13] + (op & 0xFF) * 4;
        if (op >> 11 & 1)
            r[rd] = ldr(ea);
        else
            write32(ea, r[rd]);
        break;
    }
    case 10:
    {
        u32 imm = (op & 0xFF) * 4;
        r[(op >> 8) & 7] = (op >> 11 & 1) ? r[13] + imm : ((r[15] + 4) & ~3u) + imm;
        break;
    }
    case 11:
        if ((op & 0xFF00) == 0xB000)
        {
            u32 v = (op & 0x7F) * 4;
            r[13] += (op & 0x80) ? -v : v;
        }
        else if ((op & 0x0600) == 0x0400)
        {
            u32 list = op & 0xFF;
            bool rb = op >> 8 & 1;
            if (op & 0x0800)
            {
                u32 a = r[13];
                for (int i = 0; i < 8; i++)
                    if (list >> i & 1)
                    {
                        r[i] = read32(a);
                        a += 4;
                    }
                r[13] = a + (rb ? 4 : 0);
                if (rb)
                    W(15, read32(a));
            }
            else
            {
                int n = rb;
                for (int i = 0; i < 8; i++)
                    n += list >> i & 1;
                u32 a = r[13] - 4 * n;
                r[13] = a;
                for (int i = 0; i < 8; i++)
                    if (list >> i & 1)
                    {
                        write32(a, r[i]);
                        a += 4;
                    }
                if (rb)
                    write32(a, r[14]);
            }
        }
        else
            unk(op);
        break;
    case 12:
    {
        int rb = (op >> 8) & 7;
        u32 a = r[rb], list = op & 0xFF;
        bool L = op >> 11 & 1;
        for (int i = 0; i < 8; i++)
            if (list >> i & 1)
            {
                if (L)
                    r[i] = read32(a);
                else
                    write32(a, r[i]);
                a += 4;
            }
        if (!(L && (list >> rb & 1)))
            r[rb] = a;
        break;
    }
    case 13:
        if (((op >> 8) & 15) == 15)
            swi(op & 0xFF);
        else if (cond((op >> 8) & 15))
            W(15, r[15] + 4 + (u32)((s32)(s8)(op & 0xFF) * 2));
        break;
    case 14:
        W(15, r[15] + 4 + (u32)(((s32)((u32)op << 21)) >> 20));
        break;
    case 15:
        if (!(op >> 11 & 1))
            r[14] = r[15] + 4 + (u32)(((s32)((u32)op << 21)) >> 9);
        else
        {
            u32 t = r[14] + ((op & 0x7FF) << 1);
            r[14] = (r[15] + 2) | 1;
            W(15, t);
        }
        break;
    }
}

// --------------------------------------------------------- Interrupcoes / passo
static void takeIrq()
{
    u16 if_val = io16(0x202);
    write16(0x03007FF8, read16(0x03007FF8) | if_val); // CORRECAO: Atualiza os flags da BIOS para liberar IntrWait / VBlankIntrWait
    u32 old = getCPSR();
    setMode(0x12);
    spsr[2] = old;
    r[14] = r[15] + 4;
    Ibit = true;
    T = false;
    r[15] = 0x18;
}

static int step()
{
    u32 pend = io16(0x200) & io16(0x202);
    if (pend)
    {
        halted = false;
        if ((io[0x208] & 1) && !Ibit)
            takeIrq();
    }
    if (intrWait && mode != 0x12)
    {
        u16 f = read16(0x03007FF8);
        if (f & intrMask)
        {
            write16(0x03007FF8, f & ~intrMask);
            intrWait = false;
        }
        else
        {
            if (!pend)
                halted = true;
            return 4;
        }
    }
    if (halted)
        return 4;
    branched = false;
    if (T)
    {
        thumb(read16(r[15]));
        if (!branched)
            r[15] += 2;
    }
    else
    {
        arm(read32(r[15]));
        if (!branched)
            r[15] += 4;
    }
    return 3;
}

static void initCpu()
{
    static const u32 irqCode[] = {0xE92D500F, 0xE3A00301, 0xE28FE000, 0xE510F004, 0xE8BD500F, 0xE25EF004};
    memcpy(&bios[0x18], irqCode, sizeof irqCode);
    bankSp[0] = 0x03007F00;
    bankSp[2] = 0x03007FA0;
    bankSp[3] = 0x03007FE0;
    bankLr[2] = bankLr[3] = 0;
    mode = 0x13;
    r[13] = bankSp[3];
    r[15] = 0x08000000;
    Ibit = true;
    Fbit = true;
    T = false;
    io[0] = 0x80;
    io[0x130] = 0xFF;
    io[0x131] = 0x03;
    io[0x89] = 0x02;
}

// ==================================================================== Video
static u32 fb[240 * 160];
static int lineBg[4][240], lineObj[240];
static u8 objPrio[240];
static bool objSemi[240], objWinPx[240];

static inline u16 pal16(u32 i) { return (u16)(pram[(i * 2) & 0x3FF] | pram[(i * 2 + 1) & 0x3FF] << 8); }
static inline u8 vr8(u32 a) { return a < 0x18000 ? vram[a] : 0; }
static inline u16 vr16(u32 a) { return a + 1 < 0x18000 ? (u16)(vram[a] | vram[a + 1] << 8) : 0; }
static inline u16 oam16(u32 a) { return (u16)(oam[a] | oam[a + 1] << 8); }

static void drawText(int n, int y)
{
    u16 cnt = io16(0x08 + 2 * n);
    u32 cb = ((cnt >> 2) & 3) * 0x4000, sb = ((cnt >> 8) & 31) * 0x800;
    bool c256 = cnt & 0x80;
    int size = cnt >> 14, w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256;
    int hof = io16(0x10 + 4 * n) & 0x1FF, vof = io16(0x12 + 4 * n) & 0x1FF, py = (y + vof) & (h - 1);
    for (int x = 0; x < 240; x++)
    {
        int px = (x + hof) & (w - 1), tx = px >> 3, ty = py >> 3;
        int blk = size == 0 ? 0 : size == 1 ? tx >> 5
                              : size == 2   ? ty >> 5
                                            : (tx >> 5) + ((ty >> 5) << 1);
        u16 e = vr16(sb + blk * 0x800 + (((ty & 31) * 32) + (tx & 31)) * 2);
        int fx = px & 7, fy = py & 7;
        if (e & 0x400)
            fx = 7 - fx;
        if (e & 0x800)
            fy = 7 - fy;
        u32 tile = e & 0x3FF;
        int idx;
        u16 col;
        if (c256)
        {
            idx = vr8(cb + tile * 64 + fy * 8 + fx);
            col = pal16(idx);
        }
        else
        {
            u8 b = vr8(cb + tile * 32 + fy * 4 + (fx >> 1));
            idx = (fx & 1) ? b >> 4 : b & 15;
            col = pal16((e >> 12) * 16 + idx);
        }
        lineBg[n][x] = idx ? col & 0x7FFF : -1;
    }
}

static void drawAffine(int n)
{
    int k = n - 2;
    u16 cnt = io16(0x08 + 2 * n);
    u32 cb = ((cnt >> 2) & 3) * 0x4000, sb = ((cnt >> 8) & 31) * 0x800;
    int size = 128 << (cnt >> 14);
    bool wrap = cnt & 0x2000;
    int pa = (s16)io16(0x20 + 0x10 * k), pc = (s16)io16(0x24 + 0x10 * k);
    for (int x = 0; x < 240; x++)
    {
        int tx = (refX[k] + pa * x) >> 8, ty = (refY[k] + pc * x) >> 8;
        if (wrap)
        {
            tx &= size - 1;
            ty &= size - 1;
        }
        else if (tx < 0 || ty < 0 || tx >= size || ty >= size)
        {
            lineBg[n][x] = -1;
            continue;
        }
        u8 t = vr8(sb + (ty >> 3) * (size >> 3) + (tx >> 3));
        u8 idx = vr8(cb + t * 64 + (ty & 7) * 8 + (tx & 7));
        lineBg[n][x] = idx ? pal16(idx) & 0x7FFF : -1;
    }
}

static void drawBitmap(int mode, int y, u16 dc)
{
    u32 page = (dc & 0x10) ? 0xA000 : 0;
    for (int x = 0; x < 240; x++)
    {
        int c = -1;
        if (mode == 3)
            c = vr16((y * 240 + x) * 2) & 0x7FFF;
        else if (mode == 4)
        {
            u8 i = vr8(page + y * 240 + x);
            if (i)
                c = pal16(i) & 0x7FFF;
        }
        else if (x < 160 && y < 128)
            c = vr16(page + (y * 160 + x) * 2) & 0x7FFF;
        lineBg[2][x] = c;
    }
}

static void drawObjs(int y, bool bitmap, bool oned)
{
    for (int i = 0; i < 240; i++)
    {
        lineObj[i] = -1;
        objPrio[i] = 4;
        objSemi[i] = false;
        objWinPx[i] = false;
    }
    static const u8 SW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static const u8 SH[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    for (int i = 0; i < 128; i++)
    {
        u16 a0 = oam16(i * 8), a1 = oam16(i * 8 + 2), a2 = oam16(i * 8 + 4);
        bool rs = a0 & 0x100, dbl = rs && (a0 & 0x200);
        if (!rs && (a0 & 0x200))
            continue;
        int om = (a0 >> 10) & 3, shape = a0 >> 14, sz = a1 >> 14;
        if (om == 3 || shape == 3)
            continue;
        int w = SW[shape][sz], h = SH[shape][sz], bw = dbl ? w * 2 : w, bh = dbl ? h * 2 : h;
        int dy = (y - (a0 & 0xFF)) & 0xFF;
        if (dy >= bh)
            continue;
        int ox = a1 & 0x1FF;
        if (ox >= 256)
            ox -= 512;
        if (ox + bw <= 0 || ox >= 240)
            continue;
        bool c256 = a0 & 0x2000;
        int tile = a2 & 0x3FF, prio = (a2 >> 10) & 3, pb = a2 >> 12;
        if (bitmap && tile < 512)
            continue;
        for (int px = 0; px < bw; px++)
        {
            int sx = ox + px;
            if (sx < 0 || sx >= 240)
                continue;
            int tx, ty;
            if (rs)
            {
                int g = ((a1 >> 9) & 31) * 32;
                int pa = (s16)oam16(g + 6), pbb = (s16)oam16(g + 14), pc = (s16)oam16(g + 22), pd = (s16)oam16(g + 30);
                int cx = px - bw / 2, cy = dy - bh / 2;
                tx = ((pa * cx + pbb * cy) >> 8) + w / 2;
                ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    continue;
            }
            else
            {
                tx = px;
                ty = dy;
                if (a1 & 0x1000)
                    tx = w - 1 - tx;
                if (a1 & 0x2000)
                    ty = h - 1 - ty;
            }
            int idx;
            u32 addr;
            if (c256)
            {
                u32 tn = tile + (oned ? (ty >> 3) * (w >> 3) * 2 : (ty >> 3) * 32) + (tx >> 3) * 2;
                addr = 0x10000 + ((tn * 32 + (ty & 7) * 8 + (tx & 7)) & 0x7FFF);
                idx = vr8(addr);
            }
            else
            {
                u32 tn = tile + (oned ? (ty >> 3) * (w >> 3) : (ty >> 3) * 32) + (tx >> 3);
                addr = 0x10000 + ((tn * 32 + (ty & 7) * 4 + ((tx & 7) >> 1)) & 0x7FFF);
                u8 b = vr8(addr);
                idx = (tx & 1) ? b >> 4 : b & 15;
            }
            if (!idx)
                continue;
            if (om == 2)
            {
                objWinPx[sx] = true;
                continue;
            }
            if (lineObj[sx] < 0 || prio < objPrio[sx])
            {
                lineObj[sx] = pal16(256 + (c256 ? idx : pb * 16 + idx)) & 0x7FFF;
                objPrio[sx] = prio;
                objSemi[sx] = om == 1;
            }
        }
    }
}

static int blendAlpha(int a, int b, int eva, int evb)
{
    int res = 0;
    for (int ch = 0; ch < 3; ch++)
    {
        int c = (((a >> (5 * ch)) & 31) * eva + ((b >> (5 * ch)) & 31) * evb) >> 4;
        if (c > 31)
            c = 31;
        res |= c << (5 * ch);
    }
    return res;
}
static int blendBright(int a, int evy, bool up)
{
    int res = 0;
    for (int ch = 0; ch < 3; ch++)
    {
        int c = (a >> (5 * ch)) & 31;
        c = up ? c + (((31 - c) * evy) >> 4) : c - ((c * evy) >> 4);
        res |= c << (5 * ch);
    }
    return res;
}
static inline u32 rgb(u32 c)
{
    u32 rr = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return 0xFF000000 | ((rr << 3 | rr >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
}
static bool inRange(int v, int a, int b, int lim)
{
    if (b > lim)
        b = lim;
    return a <= b ? (v >= a && v < b) : (v >= a || v < b);
}

static void renderLine(int y)
{
    u32 *out = &fb[y * 240];
    u16 dc = io16(0);
    int md = dc & 7;
    for (int k = 0; k < 2; k++)
        if (refDirty[k])
        {
            refX[k] = (s32)(io32(0x28 + 0x10 * k) << 4) >> 4;
            refY[k] = (s32)(io32(0x2C + 0x10 * k) << 4) >> 4;
            refDirty[k] = false;
        }
    if (dc & 0x80)
    {
        for (int x = 0; x < 240; x++)
            out[x] = 0xFFFFFFFF;
    }
    else
    {
        bool on[4];
        for (int n = 0; n < 4; n++)
            on[n] = dc >> (8 + n) & 1;
        if (md == 0)
        {
            for (int n = 0; n < 4; n++)
                if (on[n])
                    drawText(n, y);
        }
        else if (md == 1)
        {
            if (on[0])
                drawText(0, y);
            if (on[1])
                drawText(1, y);
            if (on[2])
                drawAffine(2);
            on[3] = false;
        }
        else if (md == 2)
        {
            on[0] = on[1] = false;
            if (on[2])
                drawAffine(2);
            if (on[3])
                drawAffine(3);
        }
        else
        {
            on[0] = on[1] = on[3] = false;
            if (on[2])
                drawBitmap(md, y, dc);
        }
        bool objOn = dc & 0x1000;
        drawObjs(y, md >= 3, dc & 0x40);
        if (!objOn)
            for (int x = 0; x < 240; x++)
                lineObj[x] = -1;

        int bgp[4];
        for (int n = 0; n < 4; n++)
            bgp[n] = io16(0x08 + 2 * n) & 3;
        bool w0 = dc & 0x2000, w1 = dc & 0x4000, wo = dc & 0x8000, anyWin = w0 || w1 || wo;
        u16 winin = io16(0x48), winout = io16(0x4A);
        bool y0 = w0 && inRange(y, io16(0x44) >> 8, io16(0x44) & 0xFF, 160), y1 = w1 && inRange(y, io16(0x46) >> 8, io16(0x46) & 0xFF, 160);
        u16 bld = io16(0x50), bla = io16(0x52);
        int bm = (bld >> 6) & 3, t1 = bld & 0x3F, t2 = (bld >> 8) & 0x3F;
        int eva = bla & 31, evb = (bla >> 8) & 31, evy = io16(0x54) & 31;
        if (eva > 16)
            eva = 16;
        if (evb > 16)
            evb = 16;
        if (evy > 16)
            evy = 16;
        int backdrop = pal16(0) & 0x7FFF;

        for (int x = 0; x < 240; x++)
        {
            u8 m = 0x3F;
            if (anyWin)
            {
                if (y0 && inRange(x, io16(0x40) >> 8, io16(0x40) & 0xFF, 240))
                    m = winin & 0x3F;
                else if (y1 && inRange(x, io16(0x42) >> 8, io16(0x42) & 0xFF, 240))
                    m = (winin >> 8) & 0x3F;
                else if (wo && objWinPx[x])
                    m = (winout >> 8) & 0x3F;
                else
                    m = winout & 0x3F;
            }
            int col[2] = {backdrop, backdrop}, id[2] = {5, 6}, found = 0;
            for (int p = 0; p < 4 && found < 2; p++)
            {
                if (objOn && (m & 0x10) && lineObj[x] >= 0 && objPrio[x] == p)
                {
                    col[found] = lineObj[x];
                    id[found++] = 4;
                }
                for (int n = 0; n < 4 && found < 2; n++)
                    if (on[n] && (m & (1 << n)) && bgp[n] == p && lineBg[n][x] >= 0)
                    {
                        col[found] = lineBg[n][x];
                        id[found++] = n;
                    }
            }
            if (found == 1)
            {
                col[1] = backdrop;
                id[1] = 5;
            }
            int c = col[0];
            if (m & 0x20)
            {
                bool semi = id[0] == 4 && objSemi[x];
                if (semi && (t2 >> id[1] & 1))
                    c = blendAlpha(col[0], col[1], eva, evb);
                else if (bm == 1 && (t1 >> id[0] & 1) && (t2 >> id[1] & 1))
                    c = blendAlpha(col[0], col[1], eva, evb);
                else if (bm == 2 && (t1 >> id[0] & 1))
                    c = blendBright(col[0], evy, true);
                else if (bm == 3 && (t1 >> id[0] & 1))
                    c = blendBright(col[0], evy, false);
            }
            out[x] = rgb(c);
        }
    }
    for (int k = 0; k < 2; k++)
    {
        refX[k] += (s16)io16(0x22 + 0x10 * k);
        refY[k] += (s16)io16(0x26 + 0x10 * k);
    }
}

static void updateKeys()
{
    const Uint8 *k = SDL_GetKeyboardState(nullptr);
    const SDL_Scancode m[10] = {SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_RETURN,
                                SDL_SCANCODE_RIGHT, SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN,
                                SDL_SCANCODE_S, SDL_SCANCODE_A};
    u16 keys = 0x3FF;
    for (int i = 0; i < 10; i++)
        if (k[m[i]])
            keys &= ~(1 << i);
    io[0x130] = keys & 0xFF;
    io[0x131] = keys >> 8;
}

// ===================================================================== Main
static std::string savPath;
static void flushSave()
{
    if (!saveDirty)
        return;
    FILE *f = fopen(savPath.c_str(), "wb");
    if (f)
    {
        if (isFlash)
            fwrite(flash, 1, sizeof flash, f);
        else if (isEeprom)
            fwrite(eepromBuf, 1, sizeof eepromBuf, f);
        else
            fwrite(sramBuf, 1, sizeof sramBuf, f);
        fclose(f);
        saveDirty = false;
    }
}
static bool findStr(const char *s)
{
    size_t n = strlen(s);
    for (u32 i = 0; i + n < romSize; i += 4)
        if (rom[i] == (u8)s[0] && !memcmp(&rom[i], s, n))
            return true;
    return false;
}

// Função pra chamar a rom

std::string openRomDialog()
{
    OPENFILENAMEA ofn;
    char szFile[260] = {0}; // Buffer para armazenar o caminho escolhido

    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = NULL;
    ofn.lpstrFile = szFile;
    ofn.lpstrFile[0] = '\0';
    ofn.nMaxFile = sizeof(szFile);
    // Filtro para mostrar apenas .gba (e opção de todos os arquivos)
    ofn.lpstrFilter = "GBA ROMs (*.gba)\0*.gba\0Todos os arquivos (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFileTitle = NULL;
    ofn.nMaxFileTitle = 0;
    ofn.lpstrInitialDir = NULL;
    // OFN_NOCHANGEDIR impede que o Windows mude o diretório de trabalho do seu emulador
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameA(&ofn) == TRUE)
    {
        return std::string(ofn.lpstrFile);
    }
    return ""; // Retorna vazio se o usuário cancelar
}

// Cada número representa uma letra em uma grade de 5x7 pixels (35 bits por caractere)
// Se o bit for 1, nós desenhamos um pixel; se for 0, deixamos vazio.
void desenharLetra(SDL_Renderer *ren, char c, int x, int y, SDL_Color cor)
{
    // 1. Criamos uma estrutura para associar o caractere ao seu mapa de bits
    struct LetraBitmap
    {
        char caractere;
        uint8_t grade[7];
    };

    // 2. Definimos o nosso dicionário de letras usando essa estrutura
    static const LetraBitmap fontes[] = {
        {'E', {0x1F, 0x10, 0x10, 0x1F, 0x10, 0x10, 0x1F}},
        {'S', {0x1F, 0x10, 0x10, 0x1F, 0x01, 0x01, 0x1F}},
        {'C', {0x1F, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
        {'O', {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1F}},
        {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
        {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
        {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
        {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
        {'R', {0x1F, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
        {'M', {0x11, 0x1B, 0x15, 0x11, 0x11, 0x11, 0x11}}};

    // 3. Procurar a letra na nossa tabela
    const uint8_t *gradeEncontrada = nullptr;
    // O número 10 é a quantidade de letras que definimos acima
    for (int i = 0; i < 10; ++i)
    {
        if (fontes[i].caractere == c)
        {
            gradeEncontrada = fontes[i].grade;
            break;
        }
    }

    if (!gradeEncontrada)
        return; // Se for espaço ou letra não cadastrada, pula

    SDL_SetRenderDrawColor(ren, cor.r, cor.g, cor.b, cor.a);
    for (int l = 0; l < 7; ++l)
    { // Percorre as 7 linhas
        for (int col = 0; col < 5; ++col)
        { // Percorre as 5 colunas de cada linha
            /// Verifica se o bit (coluna) naquela linha está ativo
            if ((gradeEncontrada[l] >> (4 - col)) & 1)
            {
                // Desenha exatamente 1 pixel lógico (a SDL amplia automaticamente)
                SDL_RenderDrawPoint(ren, x + col, y + l);
            }
        }
    }
}

// Função auxiliar para desenhar palavras inteiras
void desenharTexto(SDL_Renderer *ren, const std::string &texto, int x, int y, SDL_Color cor)
{
    for (size_t i = 0; i < texto.length(); ++i)
    {
        // 7 píxeis de distância no eixo X
        desenharLetra(ren, texto[i], x + i * 7, y, cor);
    }
}

int main(int argc, char **argv)
{
    std::string romPath;

    SDL_Window *win = SDL_CreateWindow("GBA mini", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 720, 480, SDL_WINDOW_RESIZABLE);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, 0);
    SDL_RenderSetLogicalSize(ren, 240, 160);
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 240, 160);

    const Uint64 freq = SDL_GetPerformanceFrequency(), period = (Uint64)(freq / 59.7275);
    Uint64 next = SDL_GetPerformanceCounter();
    int frame = 0;

    auto run = [](int cycles)
    { while (cycles > 0) { int k = step(); timersTick(k); soundTick(k); cycles -= k; } };

    initCpu();

    // Se passou a ROM arrastando pro executável ou pelo console
    if (argc >= 2)
    {
        romPath = argv[1];
    }
    // Se deu clique duplo no executável, abre a janela
    // Se deu clique duplo no executável, aguarda na tela inicial
    else
    {
        bool romSelected = false;

        while (!romSelected)
        {
            SDL_Event e;

            // 1. OUVIR O MUNDO (Eventos)
            while (SDL_PollEvent(&e))
            {
                // Se o utilizador fechar a janela ou apertar ESC, encerra
                if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE))
                {
                    return 0;
                }

                // Se o botão esquerdo do mouse for clicado
                if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT)
                {

                    // VERIFICAÇÃO DE DUPLO CLIQUE (TELA CHEIA)
                    if (e.button.clicks == 2)
                    {
                        Uint32 flags = SDL_GetWindowFlags(win);
                        
                        if (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) {
                            // Sai da tela cheia
                            SDL_SetWindowFullscreen(win, 0);
                        } else {
                            // Entra em tela cheia
                            SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP);
                        }

                        // Lê a nova largura (w) e altura (h) da janela atualizada
                        int w, h;
                        SDL_GetWindowSize(win, &w, &h);
                        // Força o rato a ir para o meio (largura dividida por 2, altura dividida por 2)
                        SDL_WarpMouseInWindow(win, w / 2, h / 2);
                    }

                    int mouseX = e.button.x;
                    int mouseY = e.button.y;

                    // Hit-box encolhida
                    if (mouseX >= 50 && mouseX <= 190 && mouseY >= 65 && mouseY <= 95)
                    {
                        romPath = openRomDialog();
                        if (!romPath.empty())
                        {
                            romSelected = true;
                        }
                    }
                }
            }

            // 2. LIMPAR A TELA (Fundo Rosa)
            SDL_Color cor = {0, 127, 255, 255};
            SDL_SetRenderDrawColor(ren, cor.r, cor.g, cor.b, cor.a);
            SDL_RenderClear(ren);

            // 3. DESENHAR O BOTÃO (Miolo Cinza Claro)
            SDL_Color corInterna = {160, 160, 160, 255};
            SDL_SetRenderDrawColor(ren, corInterna.r, corInterna.g, corInterna.b, corInterna.a);
            SDL_Rect mioloHorizontal = {52, 65, 136, 30};
            SDL_Rect mioloVertical = {50, 67, 140, 26};
            SDL_RenderFillRect(ren, &mioloHorizontal);
            SDL_RenderFillRect(ren, &mioloVertical);

            // 4. DESENHAR O CONTORNO (Cinza Escuro)
            SDL_Color corBorda = {80, 80, 80, 255};
            SDL_SetRenderDrawColor(ren, corBorda.r, corBorda.g, corBorda.b, corBorda.a);

            SDL_RenderDrawLine(ren, 52, 65, 187, 65);  // Topo
            SDL_RenderDrawLine(ren, 52, 94, 187, 94);  // Base
            SDL_RenderDrawLine(ren, 50, 67, 50, 92);   // Esquerda
            SDL_RenderDrawLine(ren, 189, 67, 189, 92); // Direita

            SDL_RenderDrawPoint(ren, 51, 66);  // Quina superior-esquerda
            SDL_RenderDrawPoint(ren, 188, 66); // Quina superior-direita
            SDL_RenderDrawPoint(ren, 51, 93);  // Quina inferior-esquerda
            SDL_RenderDrawPoint(ren, 188, 93); // Quina inferior-direita

            // 5. DESENHAR O TEXTO
            // Novo centro: X=68, Y=76
            desenharTexto(ren, "ESCOLHA SUA ROM", 68, 76, corBorda);

            // 6. MOSTRAR NA TELA E DESCANSAR A CPU
            SDL_RenderPresent(ren);
            SDL_Delay(16);
        }
    }

    FILE *f = fopen(romPath.c_str(), "rb");
    if (!f)
    {
        perror("ROM");
        return 1;
    }
    romSize = (u32)fread(rom, 1, sizeof rom, f);
    fclose(f);

    isFlash = findStr("FLASH_V") || findStr("FLASH512_V") || findStr("FLASH1M_V");
    isEeprom = findStr("EEPROM_V");
    if (isEeprom)
        memset(eepromBuf, 0xFF, sizeof eepromBuf);
    memset(flash, 0xFF, sizeof flash);
    memset(sramBuf, 0xFF, sizeof sramBuf);

    // Atualizado para usar romPath em vez de argv[1]
    savPath = romPath;
    size_t dot = savPath.find_last_of('.');
    savPath = (dot == std::string::npos ? savPath : savPath.substr(0, dot)) + ".sav";

    if (FILE *s = fopen(savPath.c_str(), "rb"))
    {
        size_t got = isFlash ? fread(flash, 1, sizeof flash, s) : (isEeprom ? fread(eepromBuf, 1, sizeof eepromBuf, s) : fread(sramBuf, 1, sizeof sramBuf, s));
        (void)got;
        fclose(s);
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0)
    {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }

    SDL_AudioDeviceID adev = 0;
    Uint32 audioLimit = 0;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0)
    {
        SDL_AudioSpec want, have;
        SDL_zero(want);
        SDL_zero(have);
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
        adev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
        if (adev)
        {
            sndRate = have.freq;
            audioLimit = (Uint32)(sndRate / 60 * 4 * 3);
            audioBuf.reserve((size_t)sndRate / 20 * 2);
            std::vector<s16> silence((size_t)sndRate / 60 * 2 * 2, 0);
            SDL_QueueAudio(adev, silence.data(), (Uint32)(silence.size() * sizeof(s16)));
            SDL_PauseAudioDevice(adev, 0);
        }
        else
            fprintf(stderr, "Audio indisponivel: %s\n", SDL_GetError());
    }
    else
        fprintf(stderr, "Audio indisponivel: %s\n", SDL_GetError());

    for (bool go = true; go;)
    {
        SDL_Event e;
        while (SDL_PollEvent(&e))
        {
            if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE))
                go = false;

            if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT)
            {
                if (e.button.clicks == 2)
                {
                    Uint32 flags = SDL_GetWindowFlags(win);

                    if (flags & SDL_WINDOW_FULLSCREEN_DESKTOP)
                    {
                        // Sai da tela cheia
                        SDL_SetWindowFullscreen(win, 0);
                    }
                    else
                    {
                        // Entra em tela cheia
                        SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP);
                    }

                    // Lê a nova largura (w) e altura (h) da janela atualizada
                    int w, h;
                    SDL_GetWindowSize(win, &w, &h);
                    // Força o rato a ir para o meio (largura dividida por 2, altura dividida por 2)
                    SDL_WarpMouseInWindow(win, w / 2, h / 2);
                }
            }
        }
        updateKeys();

        for (int line = 0; line < 228; line++)
        {
            io[6] = (u8)line;
            bool match = line == io[5];
            io[4] = (io[4] & ~4) | (match ? 4 : 0);
            if (match && (io[4] & 0x20))
                irq(4);
            if (line == 0)
            {
                refDirty[0] = refDirty[1] = true;
            }
            if (line == 160)
            {
                io[4] |= 1;
                if (io[4] & 8)
                    irq(1);
                dmaTrigger(1);
            }
            if (line == 227)
                io[4] &= ~1;
            io[4] &= ~2;
            run(960);
            if (line < 160)
                renderLine(line);
            io[4] |= 2;
            if (io[4] & 0x10)
                irq(2);
            if (line < 160)
                dmaTrigger(2);
            run(272);
        }

        SDL_UpdateTexture(tex, nullptr, fb, 240 * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, nullptr, nullptr);
        SDL_RenderPresent(ren);
        if (++frame % 300 == 0)
            flushSave();

        if (adev)
        {
            SDL_QueueAudio(adev, audioBuf.data(), (Uint32)(audioBuf.size() * sizeof(s16)));
            audioBuf.clear();
            for (int w = 0; w < 50 && SDL_GetQueuedAudioSize(adev) > audioLimit; w++)
                SDL_Delay(1);
            next = SDL_GetPerformanceCounter();
        }
        else
        {
            audioBuf.clear();
            Uint64 now = SDL_GetPerformanceCounter();
            if (now < next)
                SDL_Delay((Uint32)((now - next) * 1000 / freq)); // Corrigido o cálculo de atraso
            next += period;
            if (now > next + period * 5)
                next = now;
        }
    }
    flushSave();
    if (adev)
        SDL_CloseAudioDevice(adev);
    SDL_Quit();
    return 0;
}
