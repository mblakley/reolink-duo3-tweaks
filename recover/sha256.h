#ifndef RECOVER_SHA256_H
#define RECOVER_SHA256_H

/* Streaming SHA-256 for recovery receipts. Keep the statically linked camera
 * binary independent of the host's crypto libraries and kernel crypto config. */
struct sha256 {
    uint32_t h[8];
    uint64_t bytes;
    uint8_t pending[64];
};

static inline struct sha256 sha256_start(void)
{
    return (struct sha256){.h={
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    }};
}

static inline uint32_t sha256_ror(uint32_t v,unsigned shift)
{
    return (v >> shift) | (v << (32 - shift));
}

static void sha256_block(struct sha256 *s,const uint8_t *p)
{
    static const uint32_t k[64]={
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64];
    for(int i=0;i<16;i++,p+=4)
        w[i]=(uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
    for(int i=16;i<64;i++){
        uint32_t a=w[i-15],b=w[i-2];
        w[i]=w[i-16]+(sha256_ror(a,7)^sha256_ror(a,18)^(a>>3))+w[i-7]
            +(sha256_ror(b,17)^sha256_ror(b,19)^(b>>10));
    }
    uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3];
    uint32_t e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for(int i=0;i<64;i++){
        uint32_t sum1=sha256_ror(e,6)^sha256_ror(e,11)^sha256_ror(e,25);
        uint32_t choice=(e&f)^(~e&g);
        uint32_t t1=h+sum1+choice+k[i]+w[i];
        uint32_t sum0=sha256_ror(a,2)^sha256_ror(a,13)^sha256_ror(a,22);
        uint32_t majority=(a&b)^(a&c)^(b&c);
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+sum0+majority;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}

static void sha256_feed(struct sha256 *s,const uint8_t *p,size_t len)
{
    size_t pending=s->bytes%64;
    s->bytes+=len;
    if(pending){
        size_t take=64-pending;
        if(take>len) take=len;
        memcpy(s->pending+pending,p,take);
        if(pending+take<64) return;
        sha256_block(s,s->pending);
        p+=take;
        len-=take;
    }
    while(len>=64){
        sha256_block(s,p);
        p+=64;
        len-=64;
    }
    if(len) memcpy(s->pending,p,len);
}

static void sha256_end(struct sha256 *s,uint8_t digest[32])
{
    uint8_t pad[64]={0x80},len[8];
    uint64_t bits=s->bytes*8;
    for(int i=0;i<8;i++) len[i]=(uint8_t)(bits>>(56-8*i));
    size_t pending=s->bytes%64;
    sha256_feed(s,pad,pending<56?56-pending:120-pending);
    sha256_feed(s,len,sizeof(len));
    for(int i=0;i<32;i++) digest[i]=(uint8_t)(s->h[i/4]>>(24-8*(i%4)));
}
#endif
