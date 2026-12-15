/* DESRuntimeTest.c - in situ ABI/runtime test for DESPackage. */

typedef unsigned int word;
typedef unsigned char byte;
extern word _XR_GetTypeIndexS(word);
extern word _XR_ImportInterface(word, word, word);
extern void _XR_ImportProcS(word, word);
extern void _XR_DeclareGlobalFrame(word, word, word, word);
extern void _XR_Start(word);
extern int _PCR_write(int, void *, int);

char _versionStamp[] = "@(#)mob_version [1,1] DESRuntimeTest";
static struct { word f; char r[16]; } desface_type = {
    851984, "\257\300\224\161\247\160\300\105\143\307\023\100\150\000\000"
};
static word iface;
static word globalframe[4];
static void module_main(word pd) { (void)pd; }
static word module_main_pd[2] = {(word)module_main, 0};

void _XR_install_DESRuntimeTest(void)
{
    _XR_DeclareGlobalFrame((word)"DESRuntimeTest", (word)&globalframe, 0, (word)module_main_pd);
    iface = _XR_ImportInterface((word)"DESFace", _XR_GetTypeIndexS((word)&desface_type), 18);
    _XR_ImportProcS(iface, 1839367);
    _XR_ImportProcS(iface, 262913);
    _XR_ImportProcS(iface, (8u << 24) | (5u << 8));
}

typedef void (*correct_parity_fn)(word keyp, word pd);
typedef void (*random_key_fn)(word result, word pd);
typedef void (*crypt_data_fn)(word keyp, word nblks, word from, word to,
                              word direction, word mode, word seedp, word pd);

static int same8(const byte *a, const byte *b)
{
    for (int i = 0; i < 8; i++) if (a[i] != b[i]) return 0;
    return 1;
}

void _XR_run_DESRuntimeTest(void)
{
    static byte zerokey[8] = {0,0,0,0,0,0,0,0};
    static byte key[8] = {0x7c,0xa1,0x10,0x45,0x4a,0x1a,0x6e,0x57};
    static byte plain[8] = {0x01,0xa1,0xd6,0xd0,0x39,0x77,0x67,0x42};
    static byte expected[8] = {0x69,0x0f,0x5b,0x0d,0x9a,0x26,0x93,0x9b};
    static byte ones[8] = {1,1,1,1,1,1,1,1};
    byte cipher[8], back[8];
    word cpd = ((word *)iface)[7];
    word xpd = ((word*)iface)[21];
    word rpd = ((word*)iface)[9];
    correct_parity_fn cp = (correct_parity_fn)(*(word *)cpd);
    random_key_fn random_key = (random_key_fn)(*(word *)rpd);
    crypt_data_fn crypt = (crypt_data_fn)(*(word *)xpd);
    int ok, cbcok, cbccok, sumok, randok;

    cp((word)zerokey, cpd);
    crypt((word)key, 1, (word)plain, (word)cipher, 0, 0, 0, xpd);
    crypt((word)key, 1, (word)cipher, (word)back, 1, 0, 0, xpd);
    {
        byte plain5[40], enc5[40], dec5[40], seed[8], sumseed[8], sumexpect[8];
        for (int i = 0; i < 40; i++) plain5[i] = (byte)(i * 11 + 9);
        for (int i = 0; i < 8; i++) seed[i] = (byte)(i + 1);
        for (int i = 0; i < 8; i++) sumseed[i] = seed[i];
        crypt((word)key, 4, (word)plain5, (word)enc5, 0, 1, (word)seed, xpd);
        crypt((word)key, 4, (word)enc5, (word)dec5, 1, 1, (word)seed, xpd);
        cbcok = same8(plain5, dec5) && same8(plain5 + 8, dec5 + 8) &&
                same8(plain5 + 16, dec5 + 16) && same8(plain5 + 24, dec5 + 24);
        crypt((word)key, 5, (word)plain5, (word)enc5, 0, 2, (word)seed, xpd);
        crypt((word)key, 5, (word)enc5, (word)dec5, 1, 2, (word)seed, xpd);
        cbccok = 1;
        for (int n = 0; n < 5; n++) cbccok = cbccok && same8(plain5 + 8 * n, dec5 + 8 * n);
        crypt((word)key, 4, (word)plain5, 0, 0, 3, (word)sumseed, xpd);
        for (int i = 0; i < 8; i++) {
            byte xsum = seed[i];
            for (int n = 0; n < 4; n++) xsum ^= plain5[8 * n + i];
            sumexpect[i] = xsum;
        }
        sumok = same8(sumseed, sumexpect);
    }
    {
        byte rkey[8];
        random_key((word)rkey, rpd);
        randok = 1;
        for (int i = 0; i < 8; i++) {
            int bits = 0;
            for (int b = 0; b < 8; b++) bits += (rkey[i] >> b) & 1;
            if (!(bits & 1)) randok = 0;
        }
    }
    ok = same8(zerokey, ones) && same8(cipher, expected) && same8(back, plain) &&
         cbcok && cbccok && sumok && randok;
    _PCR_write(1, ok ? "DES runtime test ok\n" : "DES runtime test bad\n", ok ? 20 : 21);
    _XR_Start((word)&globalframe);
}
