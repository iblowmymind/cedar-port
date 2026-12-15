/*
 * DESPackage.c - substitute Cedar 10.1 DESFace module.
 *
 * The CSL-93-16 CD contains Cedar/release/Top/DES.df, but not the files in
 * Cedar/release/DES.  This is a clean C implementation of the software DES
 * semantics documented by the Xerox PARC archive copies of DESFace.mesa,
 * DESAux.mesa, and DESSoft.mesa (Dicentra 12/14.0, 1984).  It is written in
 * the C2C runtime ABI directly because the Cedar 10.1 module loader consumes
 * object files, not Mesa source.
 *
 * The important binary interface was recovered from Cedar 10.1's shipped
 * XNSAuthImpl.c2c.c: DESFace has 18 interface slots; CorrectParity is slot 3
 * and CryptData is slot 17.  XNSAuthentication imports only those slots.
 */

typedef unsigned int word;
typedef unsigned char byte;
typedef unsigned long long uint64;

/* A small local libgcc subset.  SPARC V8 has no 64-bit shift instruction and
 * PCR has no __ashldi3/__lshrdi3 symbols for clang's otherwise freestanding
 * output. */
typedef union { uint64 q; struct { unsigned int hi, lo; } w; } u64parts;
uint64 __lshrdi3(uint64 x, int n)
{
    u64parts in, out;
    in.q = x;
    if (n == 0) return x;
    if (n < 32) {
        out.w.hi = in.w.hi >> n;
        out.w.lo = (in.w.lo >> n) | (in.w.hi << (32 - n));
    } else {
        out.w.hi = 0;
        out.w.lo = in.w.hi >> (n - 32);
    }
    return out.q;
}
uint64 __ashldi3(uint64 x, int n)
{
    u64parts in, out;
    in.q = x;
    if (n == 0) return x;
    if (n < 32) {
        out.w.hi = (in.w.hi << n) | (in.w.lo >> (32 - n));
        out.w.lo = in.w.lo << n;
    } else {
        out.w.hi = in.w.lo << (n - 32);
        out.w.lo = 0;
    }
    return out.q;
}

extern word _XR_GetTypeIndexS(word);
extern word _XR_ExportInterface(word, word, word);
extern void _XR_ExportProcS(word, word, word);
extern void _XR_ExportVar(word, word, word);
extern void _XR_DeclareGlobalFrame(word, word, word, word);
extern void _XR_Start(word);
extern int _PCR_open(word, word, word);
extern int _PCR_read(int, word, int);
extern int _PCR_close(int);
extern int _PCR_time(word);
extern int _PCR_getpid(void);

char _versionStamp[] = "@(#)mob_version [1,1] DESPackage";

/* Type fingerprint byte string used by Cedar 10.1 XNSAuthImpl for DESFace. */
static struct { word f; char r[16]; } desface_type = {
    851984, "\257\300\224\161\247\160\300\105\143\307\023\100\150\000\000"
};

/* DES permutation and S-box tables.  Bit numbers follow the FIPS/Mesa
 * convention used by the archived Mesa sources: bit 1 is the most significant
 * bit of the block. */
static const byte ip_tab[64] = {
    58,50,42,34,26,18,10,2, 60,52,44,36,28,20,12,4,
    62,54,46,38,30,22,14,6, 64,56,48,40,32,24,16,8,
    57,49,41,33,25,17,9,1, 59,51,43,35,27,19,11,3,
    61,53,45,37,29,21,13,5, 63,55,47,39,31,23,15,7
};
static const byte fp_tab[64] = {
    40,8,48,16,56,24,64,32, 39,7,47,15,55,23,63,31,
    38,6,46,14,54,22,62,30, 37,5,45,13,53,21,61,29,
    36,4,44,12,52,20,60,28, 35,3,43,11,51,19,59,27,
    34,2,42,10,50,18,58,26, 33,1,41,9,49,17,57,25
};
static const byte e_tab[48] = {
    32,1,2,3,4,5, 4,5,6,7,8,9,
    8,9,10,11,12,13, 12,13,14,15,16,17,
    16,17,18,19,20,21, 20,21,22,23,24,25,
    24,25,26,27,28,29, 28,29,30,31,32,1
};
static const byte p_tab[32] = {
    16,7,20,21, 29,12,28,17,
    1,15,23,26, 5,18,31,10,
    2,8,24,14, 32,27,3,9,
    19,13,30,6, 22,11,4,25
};
static const byte pc1_tab[56] = {
    57,49,41,33,25,17,9, 1,58,50,42,34,26,18,
    10,2,59,51,43,35,27, 19,11,3,60,52,44,36,
    63,55,47,39,31,23,15, 7,62,54,46,38,30,22,
    14,6,61,53,45,37,29, 21,13,5,28,20,12,4
};
static const byte pc2_tab[48] = {
    14,17,11,24,1,5, 3,28,15,6,21,10,
    23,19,12,4,26,8, 16,7,27,20,13,2,
    41,52,31,37,47,55, 30,40,51,45,33,48,
    44,49,39,56,34,53, 46,42,50,36,29,32
};
static const byte shifts_tab[16] = {1,1,2,2,2,2,2,2,1,2,2,2,2,2,2,1};
static const byte sbox_tab[8][64] = {
    {14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,
     0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,
     4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,
     15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13},
    {15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,
     3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,
     0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,
     13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9},
    {10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,
     13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,
     13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,
     1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12},
    {7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,
     13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,
     10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,
     3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14},
    {2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,
     14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,
     4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,
     11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3},
    {12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,
     10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,
     9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,
     4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13},
    {4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,
     13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,
     1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,
     6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12},
    {13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,
     1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,
     7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,
     2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11}
};

static uint64 load64(word p)
{
    const byte *b = (const byte *)p;
    uint64 x = 0;
    for (int i = 0; i < 8; i++) x = (x << 8) | b[i];
    return x;
}

static void store64(word p, uint64 x)
{
    byte *b = (byte *)p;
    for (int i = 0; i < 8; i++) b[i] = (byte)(x >> (56 - 8 * i));
}

/* Permute the low inbits of x, whose bit 1 is its most significant bit.
 * The result is kept right-aligned, with output bit 1 at bit n-1. */
static uint64 permute(uint64 x, const byte *map, int n, int inbits)
{
    uint64 out = 0;
    for (int i = 0; i < n; i++) {
        int bit = (int)((x >> (inbits - map[i])) & 1);
        out = (out << 1) | (uint64)bit;
    }
    return out;
}

static uint64 rot28(uint64 x, int s)
{
    return ((x << s) | (x >> (28 - s))) & 0xfffffffULL;
}

static void make_keys(const byte *keybytes, uint64 keys[16])
{
    uint64 key = 0;
    for (int i = 0; i < 8; i++) key = (key << 8) | keybytes[i];
    uint64 pc1 = permute(key, pc1_tab, 56, 64);
    uint64 c = pc1 >> 28;
    uint64 d = pc1 & 0xfffffffULL;
    for (int i = 0; i < 16; i++) {
        c = rot28(c, shifts_tab[i]);
        d = rot28(d, shifts_tab[i]);
        keys[i] = permute((c << 28) | d, pc2_tab, 48, 56);
    }
}

static word des_f(word r, uint64 k)
{
    uint64 e = permute(r, e_tab, 48, 32) ^ k;
    word s = 0;
    for (int i = 0; i < 8; i++) {
        int six = (int)((e >> (42 - 6 * i)) & 0x3f);
        int row = ((six & 0x20) >> 4) | (six & 1);
        int col = (six >> 1) & 0xf;
        s = (s << 4) | sbox_tab[i][row * 16 + col];
    }
    return (word)permute(s, p_tab, 32, 32);
}

static uint64 des_crypt(uint64 in, const byte *keybytes, int decrypt)
{
    uint64 keys[16];
    make_keys(keybytes, keys);
    uint64 x = permute(in, ip_tab, 64, 64);
    word l = (word)(x >> 32);
    word r = (word)x;
    for (int i = 0; i < 16; i++) {
        word nl = r;
        word nr = l ^ des_f(r, keys[decrypt ? 15 - i : i]);
        l = nl;
        r = nr;
    }
    return permute(((uint64)r << 32) | l, fp_tab, 64, 64);
}

static int key_parity_ok(const byte *key)
{
    static const byte parity[128] = {
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0
    };
    for (int i = 0; i < 8; i++)
        if ((key[i] & 1) != parity[key[i] >> 1]) return 0;
    return 1;
}

static void xor64(uint64 *a, uint64 b)
{
    *a ^= b;
}

static void crypt_ecb(const byte *key, word nblks, word from, word to, int decrypt)
{
    for (word n = 0; n < nblks; n++)
        store64(to + 8 * n, des_crypt(load64(from + 8 * n), key, decrypt));
}

static void crypt_cbc(const byte *key, word nblks, word from, word to, int decrypt, word seedp)
{
    uint64 chain = seedp ? load64(seedp) : 0;
    for (word n = 0; n < nblks; n++) {
        uint64 input = load64(from + 8 * n);
        if (!decrypt) {
            uint64 out = des_crypt(input ^ chain, key, 0);
            store64(to + 8 * n, out);
            chain = out;
        } else {
            uint64 out = des_crypt(input, key, 1) ^ chain;
            store64(to + 8 * n, out);
            chain = input;
        }
    }
}

static void xor_checksum(word nblks, word from, word out)
{
    uint64 chk = 0;
    for (word n = 0; n < nblks; n++) xor64(&chk, load64(from + 8 * n));
    store64(out, chk);
}

static void crypt_cbc_check(const byte *key, word nblks, word from, word to, int decrypt, word seedp)
{
    if (nblks == 0) return;
    if (nblks == 1) {
        crypt_cbc(key, nblks, from, to, decrypt, seedp);
        return;
    }

    if (!decrypt) {
        uint64 chk = 0;
        for (word n = 0; n + 1 < nblks; n++) xor64(&chk, load64(from + 8 * n));
        crypt_cbc(key, nblks - 1, from, to, 0, seedp);
        uint64 temp = load64(from + 8 * (nblks - 1)) ^ chk ^ load64(to + 8 * (nblks - 2));
        store64(to + 8 * (nblks - 1), des_crypt(temp, key, 0));
    } else {
        uint64 secondlast = load64(from + 8 * (nblks - 2));
        crypt_cbc(key, nblks - 1, from, to, 1, seedp);
        uint64 chk = 0;
        for (word n = 0; n + 1 < nblks; n++) xor64(&chk, load64(to + 8 * n));
        uint64 temp = des_crypt(load64(from + 8 * (nblks - 1)), key, 1) ^ chk ^ secondlast;
        store64(to + 8 * (nblks - 1), temp);
    }
}

/* Cedar procedure descriptors are two words: entry point and static link. */
static word check_key_parity_proc(word keyp, word pd);
static void correct_parity_proc(word keyp, word pd);
static void crypt_data_proc(word keyp, word nblks, word from, word to,
                            word direction, word mode, word seedp, word pd);
static void get_random_iv_proc(word result, word pd);
static void get_random_key_proc(word result, word pd);
static word validate_hardware_proc(word pd);

static word check_key_parity_pd[2] = {(word)check_key_parity_proc, 0};
static word correct_parity_pd[2] = {(word)correct_parity_proc, 0};
static word get_random_iv_pd[2] = {(word)get_random_iv_proc, 0};
static word get_random_key_pd[2] = {(word)get_random_key_proc, 0};
static word validate_hardware_pd[2] = {(word)validate_hardware_proc, 0};
static word crypt_data_pd[2] = {(word)crypt_data_proc, 0};
static word hardware_exists = 0;

static void module_main(word pd)
{
    (void)pd;
}
static word module_main_pd[2] = {(word)module_main, 0};
static word globalframe[4];

static word check_key_parity_proc(word keyp, word pd)
{
    (void)pd;
    return key_parity_ok((const byte *)keyp) ? 1 : 0;
}

static void correct_parity_proc(word keyp, word pd)
{
    static const byte parity[128] = {
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
        0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0
    };
    byte *key = (byte *)keyp;
    (void)pd;
    for (int i = 0; i < 8; i++) key[i] = (byte)((key[i] & 0xfe) | parity[key[i] >> 1]);
}

static void crypt_data_proc(word keyp, word nblks, word from, word to,
                            word direction, word mode, word seedp, word pd)
{
    const byte *key = (const byte *)keyp;
    int decrypt = direction != 0;
    (void)pd;

    /* mode: ecb=0, cbc=1, cbcCheck=2, checksum=3.  The archived DESSoft
     * implementation raises BadKey for bad parity outside checksum mode.  The
     * consumers shipped on CSL-93-16 explicitly correct parity first, and this
     * substitute has no exported BadKey cell to raise, so parity is not enforced
     * here. */
    (void)key_parity_ok;
    switch (mode) {
    case 0:
        crypt_ecb(key, nblks, from, to, decrypt);
        break;
    case 1:
        crypt_cbc(key, nblks, from, to, decrypt, seedp);
        break;
    case 2:
        crypt_cbc_check(key, nblks, from, to, decrypt, seedp);
        break;
    case 3:
        if (seedp) {
            uint64 chk = load64(seedp);
            for (word n = 0; n < nblks; n++) xor64(&chk, load64(from + 8 * n));
            store64(seedp, chk);
        }
        break;
    }
}

/* DESAux mixed clock state into a DES-encrypted seed.  This substitute seeds
 * xorshift64* from /dev/urandom through PCR when available, with time and pid
 * as a fallback. */
static uint64 random_state;
static int random_seeded;

static void seed_random(void)
{
    byte seed[8];
    int fd;
    uint64 x = 0;

    if (random_seeded) return;
    random_seeded = 1;
    fd = _PCR_open((word)"/dev/urandom", 0, 0);
    if (fd >= 0 && _PCR_read(fd, (word)seed, 8) == 8) {
        for (int i = 0; i < 8; i++) x = (x << 8) | seed[i];
    }
    if (fd >= 0) (void)_PCR_close(fd);
    if (x == 0) {
        x = ((uint64)(word)_PCR_time(0) << 20) ^ (word)_PCR_getpid() ^ 0x9e3779b97f4a7c15ULL;
    }
    random_state = x;
}

static uint64 next_random(void)
{
    uint64 x;
    seed_random();
    x = random_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    random_state = x;
    return x * 2685821657736338717ULL;
}

static void get_random_iv_proc(word result, word pd)
{
    (void)pd;
    store64(result, next_random());
}

static void get_random_key_proc(word result, word pd)
{
    (void)pd;
    store64(result, next_random());
    correct_parity_proc(result, 0);
}

static word validate_hardware_proc(word pd)
{
    /* This is a software implementation, so hardwareExists is false and the
     * hardware validation entry reports false, as in the archived DESSoft. */
    (void)pd;
    return 0;
}

void _XR_install_DESPackage(void)
{
    word iface;

    _XR_DeclareGlobalFrame((word)"DESPackage", (word)&globalframe, 0,
        (word)module_main_pd);
    iface = _XR_ExportInterface((word)"DESFace",
        _XR_GetTypeIndexS((word)&desface_type), 18);

    /* XR_ExportProcS encoding: unitsOut<<24 | unitsIn<<16 | index<<8 | nargs. */
    _XR_ExportVar(iface, 0, (word)&hardware_exists);
    _XR_ExportProcS(iface, (word)check_key_parity_pd, (4u << 24) | (4u << 16) | (2u << 8) | 1u);
    _XR_ExportProcS(iface, (word)correct_parity_pd, 262913);      /* index 3, one 4-byte argument */
    _XR_ExportProcS(iface, (word)get_random_iv_pd, (8u << 24) | (4u << 8));
    _XR_ExportProcS(iface, (word)get_random_key_pd, (8u << 24) | (5u << 8));
    _XR_ExportProcS(iface, (word)validate_hardware_pd, (4u << 24) | (7u << 8));
    _XR_ExportProcS(iface, (word)crypt_data_pd, 1839367);         /* index 17, seven 4-byte arguments */
}

void _XR_run_DESPackage(void)
{
    _XR_Start((word)&globalframe);
}
