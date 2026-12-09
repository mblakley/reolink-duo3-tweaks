/* recover_mp4.c — rebuild a power-cut HEVC recording's moov from its mdat.
 *
 * A power-cut leaves ftyp + (skip placeholder) + mdat, with no moov, so the camera
 * discards it. This walks the mdat, reconstructs the VIDEO sample table (conservative
 * NAL-chaining so interleaved AAC audio is never mislabeled as video), copies the codec
 * config (hvc1/hvcC) + box templates from a REFERENCE good recording on the card, and
 * APPENDS a valid moov. The file then plays and the camera re-indexes it as normal.
 *
 * AUDIO (best-effort): the camera interleaves the stream as V-A-V-A... where each audio
 * chunk is a run of raw AAC-LC frames (no ADTS, no length prefix) that begins exactly
 * where the preceding video chunk ends. The same NAL walk that skips audio to resync the
 * video therefore hands us the exact byte range of every audio chunk. We split each chunk
 * into frames with the Helix AAC decoder (bytes-consumed per AACDecode == one frame size)
 * and emit a second 'soun' trak. If audio can't be parsed (corrupt / no ref audio trak),
 * we silently fall back to video-only — audio never blocks video recovery.
 *
 * Video frames are spaced at a fixed FPS (the camera's configured 20 fps) — exact
 * per-frame timing lives only in the lost moov, so constant-rate is the recovery on the
 * camera. The recorded rate does vary (about 19.5 to 20 fps on the 7680x2160 main stream), so
 * the playback length of a video-only recovery is approximate; for offline repair of a file whose
 * wall-clock length is known, REC_TOTAL_SECONDS=<s> spreads the samples over that length instead.
 * When audio is recovered its sample clock sets the video timing and the override is ignored.
 *
 * Reference files from the 7680x2160 firmware differ from older ones in three ways the
 * validation and the walk tolerate: the hvcC PPS ends in a zero byte, the last stts entry has
 * duration 0, and VPS/SPS/PPS precede every keyframe inside the mdat (they belong to the
 * keyframe's sample, not to samples of their own).
 *
 * Usage: recover_mp4 [--probe] <orphan.mp4> <reference_good.mp4>   (edits orphan in place)
 *   --probe: measure only (how far the frame data reaches), change nothing.
 * Builds for the camera with: aarch64-linux-gnu-gcc -O2 -static (link libhelixaac.a).
 *
 * Where the moov goes (2026-12-06). The camera's own files keep the moov in the hole at the
 * front (ftyp, moov, skip, mdat), and the camera's boot scan deletes a file it cannot read.
 * So when the orphan still has that front hole (ftyp + skip/free + mdat) and the moov fits,
 * the moov is written INTO the hole and the rest of the hole stays a skip box: the repaired
 * file has the same layout as one the camera closed itself. Otherwise it is appended.
 * The file's modification time is restored afterwards, so S99_NetState's home clean-up
 * (which deletes files modified during the current boot) does not take it for a boot stub.
 *
 * Every run prints one PROBE line to stderr: file size, mdat offset and declared size, the
 * end of the last frame the walk accepted, the last frame's offset, frame and keyframe
 * counts. That is the measurement of how much of a cut file reached the card.
 *
 * Exit: 0 = recovered, 2 = nothing to do (already has moov / no video), 1 = error,
 *       3 = unrecoverable, 4 = probe done.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>   /* ftruncate */
#include <sys/mman.h> /* mmap -- the camera has ~240 MB RAM (no swap) vs ~790 MB segments */
#include <fcntl.h>    /* open */
#include <sys/prctl.h>
#include <sys/file.h>
#include <sys/stat.h> /* stat, futimens: keep the file's mtime */
#include <sys/wait.h>
#include <time.h>
#include "sha256.h"
#ifndef NO_AUDIO
#include "aacdec.h"
#endif

#define FPS 20
#define MAXSAMP 400000
#define MAXGAP  20000
#define AAC_SAMPLES_PER_FRAME 1024
#define MIN_AAC_FRAME 16     /* a content-bearing 1024-sample AAC-LC frame is never this small */
#define MAX_AAC_FRAME 768    /* spec cap: 6144 bits per SCE (768 bytes/channel) */
#define MAX_NAL_BYTES 4000000
/* The walk resyncs across each audio chunk (raw AAC between video chunks: about 2 s of
 * 16 kHz audio, a few KB). A resync longer than this is not audio: it is the end of the
 * data actually written, followed by whatever the card's free space held before (old
 * recordings, which still contain valid-looking HEVC). Stop there instead of indexing them. */
#define MAX_RESYNC (256*1024)

static uint8_t *D; static long DLEN;
static uint32_t rd32_r(const uint8_t*b,long p){return ((uint32_t)b[p]<<24)|((uint32_t)b[p+1]<<16)|((uint32_t)b[p+2]<<8)|b[p+3];}
static uint32_t rd32(long p){return rd32_r(D,p);}
static uint16_t rd16_r(uint8_t*b,long p){return (b[p]<<8)|b[p+1];}

/* HEVC NAL helpers (functions, not macros, to avoid name-collision bugs) */
static long g_md1; static long g_resync_stop=-1;
static int base_layer_nal_type(uint8_t first){
    return (first&0x81) ? -1 : (first>>1)&0x3f;
}
static int hevc_nal_type(const uint8_t *header){
    /* Reject forbidden_zero_bit, nonzero layer ID and zero temporal_id_plus1. */
    if((header[1]&0xf8) || !(header[1]&7)) return -1;
    return base_layer_nal_type(header[0]);
}
static int nal_header(long p){
    if(p+6>g_md1) return -1;
    /* Raw AAC can resemble length-prefixed HEVC. Check this camera's base layer. */
    int t=hevc_nal_type(D+p+4);
    return t<=40 ? t : -1;
}
static int valid_nal(long p, long *len){          /* returns NAL type, or -1 */
    int t=nal_header(p);
    if(t<0) return -1;
    long l=rd32(p);
    if(l<8||l>MAX_NAL_BYTES||p+4+l>g_md1) return -1;
    *len=l; return t;
}
static int starts_au(long p, int t){
    /* A continuation slice cannot start a new picture. Parameter sets, AUDs
     * and prefix SEI go before a picture and can start its access unit. */
    if(t<0) return 0;
    if(t<=31) return (D[p+6]&0x80)!=0;
    return t==32 || t==33 || t==34 || t==35 || t==39;
}
static int truncated_continuation(long p,int indexed){
    long remaining=g_md1-p;
    if(remaining<4){
        if(indexed) return 0;
        /* At orphan EOF, the current picture may still need another slice.
         * Only rule that out if surviving bytes cannot prefix a NAL length. */
        uint32_t minimum=0;
        for(long i=0;i<remaining;i++) minimum|=(uint32_t)D[p+i]<<(24-8*i);
        return minimum<=MAX_NAL_BYTES;
    }
    long l=rd32(p);
    if(l<8 || l>MAX_NAL_BYTES || l<=remaining-4) return 0;
    /* A plausible length alone can be the start of a lost continuation.
     * Use whatever header bytes survived before keeping the final picture. */
    if(remaining==4) return 1;
    int t=remaining==5 ? base_layer_nal_type(D[p+4]) : nal_header(p);
    return t>=0 && t<=31 && (remaining<=6 || !starts_au(p,t));
}
static int chain(long q,int need){                /* valid access-unit start and >=need chained NALs */
    long l;
    for(int i=0;i<need;i++){
        int t=valid_nal(q,&l);
        if(t<0 || (i==0 && !starts_au(q,t))) return 0;
        q+=4+l;
    }
    return 1;
}

/* Parse a box without letting a child range escape its mapped parent. A cut
 * can truncate mdat; only the explicit top-level mdat call permits that. */
static int box_layout(uint8_t *b,long o,long e,int truncated,long *sz,long *hdr){
    long remaining=e-o;
    if(remaining<8) return 0;
    uint64_t n=rd32_r(b,o);
    *hdr=8;
    if(n==1){
        if(remaining<16) return 0;
        n=((uint64_t)rd32_r(b,o+8)<<32)|rd32_r(b,o+12);
        *hdr=16;
    }else if(n==0) n=(uint64_t)remaining;
    if(n<(uint64_t)*hdr || n>INT64_MAX || (!truncated && n>(uint64_t)remaining)) return 0;
    *sz=(long)n;
    return 1;
}
/* find a top-level (or within [s,e)) child box by tag; returns offset or -1, sets *bsz,*bhdr */
static long box_in(uint8_t *b, long s, long e, const char *tag, long *bsz, long *bhdr){
    long o=s;
    while(o+8<=e){
        long sz,hdr;
        int match=!memcmp(b+o+4,tag,4);
        if(!box_layout(b,o,e,match && !memcmp(tag,"mdat",4),&sz,&hdr)) break;
        if(match){ *bsz=sz; *bhdr=hdr; return o; }
        o+=sz;
    }
    return -1;
}
/* find the Nth (0-based) child trak in [s,e); returns offset or -1 */
static long box_nth(uint8_t *b, long s, long e, const char *tag, int n, long *bsz, long *bhdr){
    long o=s; int seen=0;
    while(o+8<=e){
        long sz,hdr;
        if(!box_layout(b,o,e,0,&sz,&hdr)) break;
        if(!memcmp(b+o+4,tag,4)){ if(seen==n){ *bsz=sz; *bhdr=hdr; return o; } seen++; }
        o+=sz;
    }
    return -1;
}
/* recursive descent through container boxes to find a nested tag */
static long box_find(uint8_t *b, long s, long e, const char *tag, long *bsz, long *bhdr){
    long o=s;
    while(o+8<=e){
        long sz,hdr;
        if(!box_layout(b,o,e,0,&sz,&hdr)) break;
        const char *t=(const char*)(b+o+4);
        if(!memcmp(t,tag,4)){ *bsz=sz; *bhdr=hdr; return o; }
        if(!memcmp(t,"moov",4)||!memcmp(t,"trak",4)||!memcmp(t,"mdia",4)||!memcmp(t,"minf",4)||!memcmp(t,"stbl",4)){
            long r=box_find(b,o+hdr,o+sz,tag,bsz,bhdr); if(r>=0) return r;
        }
        o+=sz;
    }
    return -1;
}
/* hdlr handler-type ('vide'/'soun') of a trak at [to,to+tsz) */
static int trak_hdlr(uint8_t*b,long to,long tsz,char out[5]){
    long sz,hd; long h=box_find(b,to+8,to+tsz,"hdlr",&sz,&hd);
    if(h<0 || sz<hd+12) return -1;
    memcpy(out,b+h+hd+8,4); out[4]=0; return 0;
}

/* growable output buffer */
static uint8_t *OB; static long OL, OC;
static void ob_need(long n){ if(OL+n>OC){ OC=(OL+n)*2+1024; OB=realloc(OB,OC);} }
static void ob_bytes(const uint8_t*p,long n){ ob_need(n); memcpy(OB+OL,p,n); OL+=n; }
static void ob_u32(uint32_t v){ uint8_t b[4]={v>>24,v>>16,v>>8,v}; ob_bytes(b,4); }
/* write a box header placeholder, return position to backpatch size */
static long ob_box_begin(const char*tag){ long at=OL; ob_u32(0); ob_bytes((const uint8_t*)tag,4); return at; }
static void ob_box_end(long at){ uint32_t sz=OL-at; OB[at]=sz>>24;OB[at+1]=sz>>16;OB[at+2]=sz>>8;OB[at+3]=sz; }

/* video sample tables (file-scope so they don't blow the stack) */
static long s_off[MAXSAMP]; static uint32_t s_sz[MAXSAMP]; static uint8_t s_key[MAXSAMP];
static long c_off[MAXSAMP]; static uint32_t c_n[MAXSAMP];
/* audio gaps (raw AAC byte ranges between video chunks) */
static long g_off[MAXGAP]; static long g_len[MAXGAP];
/* audio sample + chunk tables */
static long a_off[MAXSAMP]; static uint32_t a_sz[MAXSAMP];
static long ac_off[MAXGAP]; static uint32_t ac_n[MAXGAP];

/* The receipt keeps the original scan's exact index. Resuming never parses
 * the shortened media again, nor needs the original reference to be present. */
#define RECOVERY_MAGIC UINT64_C(0x5245434d50343033)
#define MAX_RECOVERY_INDEX (16*1024*1024)
struct recovery_state {
    uint64_t magic;
    int64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec;
    int64_t mdat, header, data_end, moov_at, moov_size;
    uint32_t seconds;
    uint8_t digest[32];
};

struct recovery_piece {
    long at, size;
    const uint8_t *bytes;
};

static int recovery_pieces(const struct recovery_state *s,const uint8_t *moov,
        struct recovery_piece pieces[3],uint8_t mdat_size[8],uint8_t skip[8]){
    if(s->mdat<8 || (s->header!=8 && s->header!=16) || s->data_end<=s->mdat ||
       s->data_end-s->mdat<=s->header || s->moov_size<8 || s->moov_size>MAX_RECOVERY_INDEX ||
       s->moov_at<8 || s->moov_at>INT64_MAX-s->moov_size ||
       rd32_r(moov,0)!=s->moov_size || memcmp(moov+4,"moov",4)) return 0;
    uint64_t mdat_len=s->data_end-s->mdat;
    if(s->header==8 && mdat_len>UINT32_MAX) return 0;
    int sz=s->header==8?4:8;
    for(int i=0;i<sz;i++) mdat_size[i]=(uint8_t)(mdat_len>>(8*(sz-1-i)));
    struct recovery_piece mdat={s->mdat+(s->header==16?8:0),sz,mdat_size};
    struct recovery_piece index={s->moov_at,s->moov_size,moov};
    if(s->moov_at==s->data_end){
        pieces[0]=mdat; pieces[1]=index; return 2;
    }
    long skip_start=s->moov_at+s->moov_size;
    if(skip_start>s->mdat) return 0;
    pieces[0]=index;
    if(skip_start==s->mdat){ pieces[1]=mdat; return 2; }
    uint64_t skip_size=s->mdat-skip_start;
    if(skip_size<8 || skip_size>UINT32_MAX) return 0;
    for(int i=0;i<4;i++) skip[i]=(uint8_t)(skip_size>>(8*(3-i)));
    memcpy(skip+4,"skip",4);
    pieces[1]=(struct recovery_piece){skip_start,8,skip};
    pieces[2]=mdat;
    return 3;
}

static long recovery_size(const struct recovery_state *s){
    return s->moov_at==s->data_end?s->data_end+s->moov_size:s->data_end;
}

static void recovery_digest(const uint8_t *b,long size,
        const struct recovery_piece *pieces,int count,uint8_t digest[32]){
    struct sha256 hash=sha256_start();
    long pos=0;
    for(int i=0;i<count;i++){
        const struct recovery_piece *piece=&pieces[i];
        if(piece->at>pos) sha256_feed(&hash,b+pos,(size_t)(piece->at-pos));
        sha256_feed(&hash,piece->bytes,(size_t)piece->size);
        pos=piece->at+piece->size;
    }
    if(size>pos) sha256_feed(&hash,b+pos,(size_t)(size-pos));
    sha256_end(&hash,digest);
}

static int write_at(int fd,const void *data,size_t size,off_t at){
    const uint8_t *p=data;
    while(size){
        ssize_t n=pwrite(fd,p,size,at);
        if(n<0 && errno==EINTR) continue;
        if(n<=0){ if(n==0) errno=EIO; return -1; }
        p+=n; size-=(size_t)n; at+=n;
    }
    return 0;
}

static int save_recovery(const char *path,const struct recovery_state *state,const uint8_t *moov){
    char *temp;
    if(asprintf(&temp,"%s.tmp.XXXXXX",path)<0){ errno=ENOMEM; return -1; }
    int fd=mkstemp(temp);
    if(fd<0){ free(temp); return -1; }
    int ok=write_at(fd,state,sizeof(*state),0)==0 &&
        write_at(fd,moov,(size_t)state->moov_size,sizeof(*state))==0 && fsync(fd)==0
        && renameat2(AT_FDCWD,temp,AT_FDCWD,path,RENAME_NOREPLACE)==0 && syncfs(fd)==0;
    if(close(fd)<0) ok=0;
    if(!ok) unlink(temp);
    free(temp);
    return ok ? 0 : -1;
}

static int read_recovery(const char *path,struct recovery_state *state,uint8_t **moov){
    int fd=open(path,O_RDONLY|O_NOFOLLOW);
    if(fd<0) return errno==ENOENT ? 0 : -1;
    struct stat st;
    int ok=fstat(fd,&st)==0 && S_ISREG(st.st_mode)
        && read(fd,state,sizeof(*state))==sizeof(*state) && state->magic==RECOVERY_MAGIC
        && state->moov_size>=8 && state->moov_size<=MAX_RECOVERY_INDEX
        && st.st_size==(off_t)sizeof(*state)+state->moov_size;
    if(ok){
        *moov=malloc((size_t)state->moov_size);
        ok=*moov && read(fd,*moov,(size_t)state->moov_size)==state->moov_size;
    }
    close(fd);
    if(!ok){ errno=EINVAL; return -1; }
    return 1;
}

static char *recovery_name(const char *source,uint32_t duration,int managed){
    if(!managed) return strdup(source);
    const char *base=strrchr(source,'/');
    base=base?base+1:source;
    const char *f1=strchr(base,'_');
    const char *f2=f1?strchr(f1+1,'_'):NULL;
    const char *start=f2?f2+1:NULL;
    const char *end=start?strchr(start,'_'):NULL;
    const char *suffix=end?strchr(end+1,'_'):NULL;
    size_t len=suffix?strlen(suffix):0;
    if(!suffix || end-start!=6 || suffix-end!=7 || len<6 || strcmp(suffix+len-4,".mp4") ||
       strspn(start,"0123456789")!=6 || strspn(end+1,"0123456789")!=6) return NULL;
    int hour=(start[0]-'0')*10+start[1]-'0';
    int min=(start[2]-'0')*10+start[3]-'0';
    int sec=(start[4]-'0')*10+start[5]-'0';
    if(hour>=24 || min>=60 || sec>=60) return NULL;
    unsigned time=(unsigned)(((uint64_t)hour*3600+min*60+sec+duration)%86400);
    char *dest;
    if(asprintf(&dest,"%.*s%02u%02u%02u%s",(int)(end-source)+1,source,
            time/3600,(time/60)%60,time%60,suffix)<0) return NULL;
    return dest;
}

static int matches_recovery(int fd,long size,const struct recovery_state *state,
        const struct recovery_piece *pieces,int count){
    if(size<state->data_end || (!count && size!=recovery_size(state))) return 0;
    uint8_t *b=mmap(NULL,(size_t)size,PROT_READ,MAP_PRIVATE,fd,0);
    if(b==MAP_FAILED) return 0;
    uint8_t digest[32];
    recovery_digest(b,recovery_size(state),pieces,count,digest);
    munmap(b,(size_t)size);
    return !memcmp(digest,state->digest,sizeof(digest));
}

static int record_complete(int fd,const char *dest,const char *state_path,uint32_t seconds){
    if(syncfs(fd)<0 || unlink(state_path)<0 || close(fd)<0){
        perror("persist final name and retire recovery state");return 1;
    }
    printf("RECOVERED_DURATION_SEC=%u\nRECOVERED_PATH=%s\n",seconds,dest);
    return 0;
}

static int apply_recovery(const char *source,const char *staged,const char *dest,
        const char *state_path,const struct recovery_state *s,const uint8_t *moov,
        const struct stat *original){
    struct recovery_piece pieces[3];
    uint8_t mdat_len[8],skip[8];
    int count=recovery_pieces(s,moov,pieces,mdat_len,skip);
    if(!count){fprintf(stderr,"invalid recorded index plan\n");return 1;}

    int fd=open(staged,O_RDWR|O_NOFOLLOW);
    int already_staged=fd>=0,already_published=0;
    if(fd<0 && errno==ENOENT){
        fd=open(source,O_RDWR|O_NOFOLLOW);
        if(fd<0 && errno==ENOENT){
            fd=open(dest,O_RDONLY|O_NOFOLLOW);
            already_published=fd>=0;
        }
    }
    if(fd<0 || flock(fd,LOCK_EX|LOCK_NB)<0){perror("open pending recording exclusively");return 1;}
    struct stat st;
    if(fstat(fd,&st)<0 || !S_ISREG(st.st_mode)){
        fprintf(stderr,"pending recording is not a regular file\n");return 1;
    }
    if(!original && !already_staged && (already_published || !strcmp(source,dest)) &&
       st.st_mtim.tv_sec==s->mtime_sec && st.st_mtim.tv_nsec==s->mtime_nsec &&
       matches_recovery(fd,st.st_size,s,NULL,0))
        return record_complete(fd,dest,state_path,s->seconds);
    if(already_published || (original && (already_staged || st.st_dev!=original->st_dev ||
       st.st_ino!=original->st_ino || st.st_size!=original->st_size ||
       st.st_ctim.tv_sec!=original->st_ctim.tv_sec || st.st_ctim.tv_nsec!=original->st_ctim.tv_nsec)) ||
       (!original && !matches_recovery(fd,st.st_size,s,pieces,count))){
        fprintf(stderr,"recovery receipt does not match recording bytes\n");return 1;
    }

    if((!already_staged && renameat2(AT_FDCWD,source,AT_FDCWD,staged,RENAME_NOREPLACE)<0) || syncfs(fd)<0){
        perror("persist staged pathname");return 1;
    }
    for(int i=0;i<count;i++){
        if(write_at(fd,pieces[i].bytes,(size_t)pieces[i].size,pieces[i].at)<0){
            perror("write staged index");return 1;
        }
    }
    struct timespec ts[2]={{s->atime_sec,s->atime_nsec},{s->mtime_sec,s->mtime_nsec}};
    if(ftruncate(fd,recovery_size(s))<0 || fsync(fd)<0 || futimens(fd,ts)<0 || fsync(fd)<0){
        perror("persist staged index and timestamps");return 1;
    }
    if(renameat2(AT_FDCWD,staged,AT_FDCWD,dest,RENAME_NOREPLACE)<0){
        perror("publish corrected name; recording retained outside scan");return 1;
    }
    return record_complete(fd,dest,state_path,s->seconds);
}

static int timing_box(uint8_t *b,long off,long size,long v0_size,long v1_size){
    if(off<0 || size<9 || rd32_r(b,off)==1) return 0;
    return (b[off+8]==0 && size>=v0_size) || (b[off+8]==1 && size>=v1_size);
}

static long child_body(uint8_t *b,long start,long end,const char *name,long *body_end){
    long size,header;
    if(start<0) return -1;
    long pos=box_in(b,start,end,name,&size,&header);
    if(pos<0) return -1;
    *body_end=pos+size;
    return pos+header;
}

static int count_table(uint8_t *b,long start,long end,const char *name,
        long width,long *entries,uint32_t *count){
    long limit;
    long body=child_body(b,start,end,name,&limit);
    if(body<0 || limit-body<8 || b[body]!=0) return 0;
    *count=rd32_r(b,body+4);
    *entries=body+8;
    return *count && (uint64_t)*count*width==(uint64_t)(limit-*entries);
}

static int hevc_id(const uint8_t *bytes,unsigned bits,unsigned *next,unsigned limit){
    unsigned zeros=0;
    for(;;){
        if(*next>=bits) return 0;
        unsigned pos=(*next)++;
        if(bytes[pos/8] & (0x80u>>(pos%8))) break;
        if(++zeros>6) return 0;
    }
    if(zeros>bits-*next) return 0;
    unsigned code=1;
    for(unsigned i=0;i<zeros;i++){
        unsigned pos=(*next)++;
        code=(code<<1) | ((bytes[pos/8]>>(7-pos%8))&1);
    }
    return code-1<=limit;
}

static int pps_prefix(const uint8_t *nal,unsigned len){
    /* Some camera firmware pads the hvcC PPS with trailing zero bytes after the RBSP stop bit. */
    while(len>4 && !nal[len-1]) len--;
    if(len<4 || !nal[len-1]) return 0;
    unsigned syntax_bits=(len-2)*8-1;
    for(unsigned last=nal[len-1]; !(last&1); last>>=1) syntax_bits--;
    /* The two H.265 IDs occupy at most 22 bits. The first byte contains
     * the first code's delimiter, so no emulation-prevention byte is in the IDs. */
    unsigned next=0;
    return hevc_id(nal+2,syntax_bits,&next,63) && hevc_id(nal+2,syntax_bits,&next,15)
        && syntax_bits-next>=7;
}

static int hevc_description(uint8_t *b,long entry,long end){
    if(end-entry<78) return 0;
    long limit;
    long pos=child_body(b,entry+78,end,"hvcC",&limit);
    if(pos<0 || limit-pos<23 || b[pos]!=1 || (b[pos+21]&3)!=3) return 0;
    unsigned arrays=b[pos+22];
    pos+=23;
    unsigned required=0;
    for(unsigned i=0;i<arrays;i++){
        if(limit-pos<3) return 0;
        unsigned type=b[pos]&63, count=rd16_r(b,pos+1);
        pos+=3;
        if(count && (type==33 || type==34)) required|=1u<<(type-33);
        for(unsigned j=0;j<count;j++){
            if(limit-pos<2) return 0;
            unsigned len=rd16_r(b,pos);
            pos+=2;
            if(len<2 || len>limit-pos || hevc_nal_type(b+pos)!=(int)type) return 0;
            if(type==34 && !pps_prefix(b+pos,len)) return 0;
            pos+=len;
        }
    }
    return required==3 && pos==limit;
}

static int track_description(uint8_t *b,long start,long end,int video){
    long lim,size,header;
    long p=child_body(b,start,end,"stsd",&lim);
    /* The recovered stsc refers to the sole camera sample description. */
    if(p<0 || lim-p<8 || b[p] || rd32_r(b,p+4)!=1) return 0;
    p+=8;
    if(!box_layout(b,p,lim,0,&size,&header) || p+size!=lim || header!=8) return 0;
    if(video)
        return (!memcmp(b+p+4,"hvc1",4) || !memcmp(b+p+4,"hev1",4))
            && hevc_description(b,p+header,lim);
    if(memcmp(b+p+4,"mp4a",4) || size<36 || rd16_r(b,p+16)!=0) return 0;
    long esds_end;
    long esds=child_body(b,p+36,lim,"esds",&esds_end);
    return esds>=0 && esds_end-esds>4;
}

static int track_index(uint8_t *b,long tr,long end,int video,long media_start,long media_end){
    long lim=0,media_info_end=0,stbl_end;
    long mdia=child_body(b,tr,end,"mdia",&lim);
    long minf=child_body(b,mdia,lim,"minf",&media_info_end);
    long info=child_body(b,minf,media_info_end,video?"vmhd":"smhd",&lim);
    if(info<0 || lim-info<(video?12:8)) return 0;
    long data=child_body(b,minf,media_info_end,"dinf",&lim);
    long entry=child_body(b,data,lim,"dref",&lim);
    if(entry<0 || lim-entry<16 || !rd32_r(b,entry+4)) return 0;
    long stbl=child_body(b,minf,media_info_end,"stbl",&stbl_end);
    if(stbl<0 || !track_description(b,stbl,stbl_end,video)) return 0;
    long sizes=child_body(b,stbl,stbl_end,"stsz",&lim);
    if(sizes<0 || lim-sizes<12 || b[sizes]) return 0;
    uint32_t uniform=rd32_r(b,sizes+4), samples=rd32_r(b,sizes+8);
    sizes+=12;
    if(!samples || (uniform?0:(uint64_t)samples*4)!=(uint64_t)(lim-sizes)) return 0;

    long time,layout,chunks;
    uint32_t timings,layouts,chunk_count;
    if(!count_table(b,stbl,stbl_end,"stts",8,&time,&timings) ||
       !count_table(b,stbl,stbl_end,"stsc",12,&layout,&layouts)) return 0;
    uint64_t timed=0;
    for(uint32_t i=0;i<timings;i++,time+=8){
        uint32_t n=rd32_r(b,time);
        if(!n || (!rd32_r(b,time+4) && (i+1!=timings || n!=1)) || (timed+=n)>samples) return 0;   /* only the final sample may have duration 0 */
    }
    if(timed!=samples) return 0;
    int width=4;
    if(!count_table(b,stbl,stbl_end,"stco",width,&chunks,&chunk_count)){
        if(child_body(b,stbl,stbl_end,"stco",&lim)>=0) return 0;
        width=8;
        if(!count_table(b,stbl,stbl_end,"co64",width,&chunks,&chunk_count)) return 0;
    }

    uint32_t sample=0,per_chunk=0,last_first=0;
    uint64_t prev_end=media_start;
    for(uint64_t i=1;i<=chunk_count;i++,chunks+=width){
        if(layouts && rd32_r(b,layout)==i){
            last_first=(uint32_t)i;
            per_chunk=rd32_r(b,layout+4);
            if(!per_chunk || rd32_r(b,layout+8)!=1) return 0;
            layout+=12;
            layouts--;
        }
        if(!per_chunk || per_chunk>samples-sample || (layouts && rd32_r(b,layout)<=last_first)) return 0;
        uint64_t offset=rd32_r(b,chunks);
        if(width==8) offset=offset<<32 | rd32_r(b,chunks+4);
        if(offset<prev_end || offset>=(uint64_t)media_end) return 0;
        uint64_t bytes=(uint64_t)per_chunk*uniform;
        if(!uniform){
            for(uint32_t j=0;j<per_chunk;j++){
                uint32_t n=rd32_r(b,sizes+(long)(sample+j)*4);
                if(!n) return 0;
                bytes+=n;
            }
        }
        if(bytes>(uint64_t)media_end-offset) return 0;
        prev_end=offset+bytes;
        sample+=per_chunk;
    }
    return !layouts && sample==samples;
}

static int valid_index(uint8_t *b,long size){
    long mdat_size,mdat_header,movsz,movhdr;
    long moov=box_in(b,0,size,"moov",&movsz,&movhdr);
    long mdat=box_in(b,0,size,"mdat",&mdat_size,&mdat_header);
    if(moov<0 || mdat<0 || mdat_size>size-mdat) return 0;
    long end=moov+movsz,sz=0,hdr;
    long mvhd=box_in(b,moov+movhdr,end,"mvhd",&sz,&hdr);
    if(!timing_box(b,mvhd,sz,108,120)) return 0;
    int found_video=0;
    for(int i=0;;i++){
        long trsz,trhdr;
        long tr=box_nth(b,moov+movhdr,end,"trak",i,&trsz,&trhdr);
        if(tr<0) return found_video;
        char type[5];
        if(trhdr!=8 || trak_hdlr(b,tr,trsz,type)<0) return 0;
        int video=!strcmp(type,"vide");
        if(!video && strcmp(type,"soun")) continue;
        long tkhd=box_in(b,tr+8,tr+trsz,"tkhd",&sz,&hdr);
        if(!timing_box(b,tkhd,sz,92,104)) return 0;
        long mdhd=box_find(b,tr+8,tr+trsz,"mdhd",&sz,&hdr);
        if(!timing_box(b,mdhd,sz,32,44) ||
           !track_index(b,tr+8,tr+trsz,video,mdat+mdat_header,mdat+mdat_size)) return 0;
        found_video|=video;
    }
}

/* BusyBox on this camera has neither timeout nor setsid. Claim the entire
 * worker group at fork, before it can open card files, and supervise it here.
 * Return 125 when the kernel still holds a process after the bounded grace. */
static int run_watchdog(const char *limit,char **command){
    char *end;
    long seconds=strtol(limit,&end,10);
    if(end==limit || *end || seconds<1 || seconds>300) return 125;
    struct timespec start,now,pause={0,100000000};
    if(clock_gettime(CLOCK_MONOTONIC,&start)<0 || prctl(PR_SET_CHILD_SUBREAPER,1)<0) return 125;
    pid_t child=fork();
    if(child<0) return 125;
    if(child==0){
        if(setpgid(0,0)<0) _exit(125);
        execvp(command[0],command);
        _exit(127);
    }
    /* Both sides set it, so timeout cannot race an ungrouped launcher. */
    setpgid(child,child);
    int result=125,stop_code=0;
    for(;;){
        siginfo_t exit={0};
        /* Leave the leader unreaped until its process group has been signalled. */
        if(waitid(P_PID,child,&exit,WEXITED|WNOHANG|WNOWAIT)<0 && errno!=EINTR){ stop_code=125; break; }
        if(exit.si_pid==child) break;
        if(clock_gettime(CLOCK_MONOTONIC,&now)<0 || now.tv_sec-start.tv_sec>seconds ||
           (now.tv_sec-start.tv_sec==seconds && now.tv_nsec>=start.tv_nsec)){ stop_code=124; break; }
        nanosleep(&pause,NULL);
    }
    kill(-child,SIGKILL);
    kill(child,SIGKILL); /* safe while the parent still owns the unreaped child */
    for(int i=0;i<20;i++){
        pid_t done;
        int status;
        while((done=waitpid(-1,&status,WNOHANG))>0){
            if(done==child) result=WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
        }
        if(done<0 && errno==ECHILD) return stop_code?stop_code:result;
        nanosleep(&pause,NULL);
    }
    fprintf(stderr,"worker descendants still present; filesystem release unverified\n");
    return 125;
}

int main(int argc,char**argv){
    if(argc>=4 && !strcmp(argv[1],"--watch-worker")) return run_watchdog(argv[2],argv+3);
    int probe=0,index_only=0;
    const char *prefix=NULL;
    if(argc>1 && !strcmp(argv[1],"--probe")){ probe=1; argv++; argc--; }
    if(argc>1 && !strcmp(argv[1],"--has-index")){ index_only=1; argv++; argc--; }
    if(argc>2 && !strcmp(argv[1],"--stage-prefix")){ prefix=argv[2]; argv+=2; argc-=2; }
    if(argc<(index_only?2:3)){
        fprintf(stderr,"usage: recover_mp4 [--probe|--stage-prefix path] orphan.mp4 reference.mp4\n"
                       "       recover_mp4 --has-index recording.mp4\n");
        return 1;
    }
    int g_dbg = getenv("REC_DEBUG")!=NULL;
    int managed=prefix!=NULL;
    if(!prefix) prefix=argv[1];
    char *staged=NULL,*state_path=NULL;
    if(!probe && !index_only){
        if(asprintf(&staged,"%s.recovering",prefix)<0 ||
           asprintf(&state_path,"%s.recover-state",prefix)<0){perror("recovery paths");return 1;}
        struct recovery_state pending;
        uint8_t *moov=NULL;
        int found=read_recovery(state_path,&pending,&moov);
        if(found<0){perror("read recovery state");return 1;}
        if(found){
            char *target=recovery_name(argv[1],pending.seconds,managed);
            if(!target){fprintf(stderr,"cannot derive final recording name\n");return 1;}
            return apply_recovery(argv[1],staged,target,state_path,&pending,moov,NULL);
        }
        struct stat entry;
        if(lstat(staged,&entry)==0 || errno!=ENOENT){
            fprintf(stderr,"stage exists without a valid recovery receipt\n");return 1;
        }
    }
    /* mmap the orphan (demand-paged). Segments are ~790 MB but the camera has
     * ~240 MB RAM and no swap, so malloc+fread would OOM; mmap keeps only the
     * pages the NAL walk touches resident (clean, file-backed, reclaimable). */
    int fd=open(argv[1],O_RDONLY|O_NOFOLLOW); if(fd<0){perror("orphan");return 1;}
    struct stat st0;
    if(fstat(fd,&st0)<0 || !S_ISREG(st0.st_mode) || st0.st_size<8){
        fprintf(stderr,"invalid recording input\n");close(fd);return 3;
    }
    DLEN=st0.st_size;
    D=mmap(NULL,(size_t)DLEN,PROT_READ,MAP_PRIVATE,fd,0); close(fd);
    if(D==MAP_FAILED){perror("mmap orphan");return 1;}

    long bsz,bhdr;
    int has_moov=valid_index(D,DLEN);
    if(index_only) return has_moov?2:3;
    if(has_moov && !probe){ fprintf(stderr,"already has moov; skip\n"); return 2; }
    if(!probe && box_in(D,0,DLEN,"moov",&bsz,&bhdr)>=0){
        fprintf(stderr,"existing index is incomplete; left unchanged\n");return 3;
    }
    long mdat=box_in(D,0,DLEN,"mdat",&bsz,&bhdr);
    if(mdat<0){ fprintf(stderr,"PROBE size=%ld moov=%d mdat=none\n",DLEN,has_moov); fprintf(stderr,"no mdat\n"); return 3; }   /* unrecoverable */
    long mdat_declared=bsz;
    long md0=mdat+bhdr, md1=bsz<=DLEN-mdat?mdat+bsz:DLEN;
    /* Without a moov the declared mdat size is not a record of what was written (it can be
     * a placeholder), so walk to the end of the file; the walk itself finds where the
     * frame data stops. */
    if(!has_moov) md1=DLEN;
    /* the front hole: ftyp, then skip/free boxes (a repair stopped mid-write leaves a
     * 'free' box in front of the 'skip'), then the mdat */
    long hole=-1, hole_sz=0;
    long fsz,fhd; long ft=box_in(D,0,DLEN,"ftyp",&fsz,&fhd);
    if(ft==0 && fsz>=8 && fsz+8<=mdat){ long h=fsz;
        while(h+8<=mdat){ long hs=rd32(h);
          if(hs<8 || (memcmp(D+h+4,"skip",4) && memcmp(D+h+4,"free",4))) break;
          h+=hs; }
        if(h==mdat){ hole=fsz; hole_sz=mdat-fsz; } }
    g_md1=md1;

    /* ---- conservative video walk (records audio gaps as a side effect) ---- */
    long N=0, NC=0, NG=0; long cur_coff=-1; uint32_t cur_cn=0;
    long p=md0;
    while(p+8<=md1){
        long ln; int t=valid_nal(p,&ln);
        if(starts_au(p,t)){
            long au_off=p; uint32_t au_sz=ln+4; uint8_t is_key=(t>=16&&t<=23)?1:0; p+=4+ln;
            /* Parameter sets / SEI that precede a picture belong to that picture's sample, so a
             * new access unit only starts once the current one already holds a slice. */
            int has_vcl=(t<=31);
            while(p+8<=md1){
                long ln2; int t2=valid_nal(p,&ln2);
                if(t2<0) break;
                if(starts_au(p,t2) && has_vcl) break;
                if(t2<=31) has_vcl=1;
                au_sz+=ln2+4; if(t2>=16&&t2<=23) is_key=1; p+=4+ln2;
            }
            /* Parameter sets with no slice after them are not a picture. A camera writes the
             * picture straight after its parameter sets, so this is where a power cut fell
             * between the two (or inside the slice): the recoverable video ends here. */
            if(!has_vcl) break;
            /* A power cut may leave the first slice intact and truncate the
             * next slice of the same picture. Do not index that partial frame. */
            if(truncated_continuation(p,has_moov)) break;
            if(cur_coff<0){ cur_coff=au_off; cur_cn=0; }
            if(N<MAXSAMP){ s_off[N]=au_off; s_sz[N]=au_sz; s_key[N]=is_key; N++; cur_cn++; }
            if(!chain(p,2)){ if(NC<MAXSAMP){ c_off[NC]=cur_coff; c_n[NC]=cur_cn; NC++; } cur_coff=-1; }
        } else {
            if(cur_coff>=0){ if(NC<MAXSAMP){ c_off[NC]=cur_coff; c_n[NC]=cur_cn; NC++; } cur_coff=-1; }
            long q=p+1; int found=0;
            while(q+8<=md1 && q-p<=MAX_RESYNC){ if(chain(q,5)){found=1;break;} q++; }
            if(!found && q-p>MAX_RESYNC) g_resync_stop=p;
            long gend = found ? q : md1;            /* gap = audio chunk (or trailing audio) */
            if(!found){
                /* The trailing audio chunk is followed by the end of what was written, then
                 * the card's old contents, which can hold old audio that decodes cleanly.
                 * Bound it by the largest audio chunk seen so far in this file. */
                long cap=16384; for(long gi=0;gi<NG;gi++) if(g_len[gi]+g_len[gi]/8+1024>cap) cap=g_len[gi]+g_len[gi]/8+1024;
                if(gend-p>cap) gend=p+cap;
            }
            if(gend>p && NG<MAXGAP){ g_off[NG]=p; g_len[NG]=gend-p; NG++;
                if(g_dbg) fprintf(stderr,"GAP %ld off=%ld len=%ld found=%d\n",NG-1,p,gend-p,found); }
            if(!found) break;
            p=q;
        }
    }
    if(cur_coff>=0){ if(NC<MAXSAMP){ c_off[NC]=cur_coff; c_n[NC]=cur_cn; NC++; } }
    long NK=0, lastkey=-1; for(long i=0;i<N;i++) if(s_key[i]){ NK++; lastkey=s_off[i]; }
    long vend = N>0 ? s_off[N-1]+s_sz[N-1] : md0;
    fprintf(stderr,"PROBE size=%ld moov=%d hole=%ld+%ld mdat=%ld declared=%ld frames=%ld keyframes=%ld"
                   " last_frame=%ld last_key=%ld video_end=%ld past_video_end=%ld resync_stop=%ld\n",
            DLEN,has_moov,hole,hole_sz,mdat,mdat_declared,N,NK,N>0?s_off[N-1]:-1,lastkey,vend,DLEN-vend,g_resync_stop);
    if(probe) return 4;
    if(N<1){ fprintf(stderr,"no video samples recovered\n"); return 3; }  /* unrecoverable */
    fprintf(stderr,"recovered %ld video samples in %ld chunks, %ld keyframes, %ld audio gaps\n",N,NC,NK,NG);

    /* ---- reference templates ---- */
    int rfd=open(argv[2],O_RDONLY); if(rfd<0){perror("reference");return 1;}
    long RLEN=lseek(rfd,0,SEEK_END);
    uint8_t*R=mmap(NULL,(size_t)RLEN,PROT_READ,MAP_PRIVATE,rfd,0); close(rfd);
    if(R==MAP_FAILED){perror("mmap reference");return 1;}  /* only the moov pages fault in */
    if(!valid_index(R,RLEN)){fprintf(stderr,"reference index is incomplete\n");return 1;}
    long rmoov=box_in(R,0,RLEN,"moov",&bsz,&bhdr);
    long rms=rmoov+bhdr, rme=rmoov+bsz;
    long sz,hd;
    long o_mvhd=box_find(R,rms,rme,"mvhd",&sz,&hd); long mvhd_sz=sz;
    /* locate the VIDEO trak (by hdlr, not position) */
    long o_vtrak=-1, vt_sz=0; int ti=0; long tsz_i,thd_i;
    for(;;){ long to=box_nth(R,rms,rme,"trak",ti,&tsz_i,&thd_i); if(to<0) break;
             char ht[5]; if(trak_hdlr(R,to,tsz_i,ht)==0 && !memcmp(ht,"vide",4)){o_vtrak=to;vt_sz=tsz_i;break;} ti++; }
    if(o_vtrak<0){ fprintf(stderr,"ref no video trak\n"); return 1; }
    long ts=o_vtrak+8, te=o_vtrak+vt_sz;
    long o_tkhd=box_find(R,ts,te,"tkhd",&sz,&hd); long tkhd_sz=sz;
    long o_mdhd=box_find(R,ts,te,"mdhd",&sz,&hd); long mdhd_sz=sz;
    long o_hdlr=box_find(R,ts,te,"hdlr",&sz,&hd); long hdlr_sz=sz;
    long o_vmhd=box_find(R,ts,te,"vmhd",&sz,&hd); long vmhd_sz=sz;
    long o_dinf=box_find(R,ts,te,"dinf",&sz,&hd); long dinf_sz=sz;
    long o_stsd=box_find(R,ts,te,"stsd",&sz,&hd); long stsd_sz=sz;
    if(o_mvhd<0||o_tkhd<0||o_mdhd<0||o_hdlr<0||o_vmhd<0||o_dinf<0||o_stsd<0 ||
       !timing_box(R,o_mvhd,mvhd_sz,28,36) || !timing_box(R,o_tkhd,tkhd_sz,32,40) ||
       !timing_box(R,o_mdhd,mdhd_sz,28,36)){ fprintf(stderr,"ref missing or truncated boxes\n"); return 1; }
    /* timescales */
    long mdp=o_mdhd+8; int mver=R[mdp];
    uint32_t media_ts = mver==0 ? rd32_r(R,mdp+12) : rd32_r(R,mdp+20);
    long mvp=o_mvhd+8; int vver=R[mvp];
    uint32_t movie_ts = vver==0 ? rd32_r(R,mvp+12) : rd32_r(R,mvp+20);
    if(media_ts==0) media_ts=90000; if(movie_ts==0) movie_ts=1000;
    uint32_t delta = media_ts/FPS; if(delta==0) delta=media_ts/20+1;
    uint32_t dur_media=(uint32_t)((uint64_t)N*delta);
    /* Offline use: cameras that record a variable frame rate do not run at the fixed FPS above.
     * REC_TOTAL_SECONDS spreads the samples over a known wall-clock duration instead. Unset on the camera.
     * Recovered audio, below, replaces this with its own clock. */
    { const char *ts=getenv("REC_TOTAL_SECONDS"); double secs=ts?atof(ts):0;
      /* Durations are 32-bit in media units: keep N*delta below 2^32 (about 13 h at 90 kHz). */
      double span=secs*(double)media_ts;
      if(N>0 && secs>=1 && span<4294967295.0){ delta=(uint32_t)(span/N); if(delta==0) delta=1; dur_media=(uint32_t)((uint64_t)N*delta); }
      else if(ts) fprintf(stderr,"REC_TOTAL_SECONDS=%s ignored (out of range)\n",ts); }
    uint32_t dur_movie=(uint32_t)((uint64_t)dur_media*movie_ts/media_ts);
    fprintf(stderr,"media_ts=%u movie_ts=%u delta=%u dur=%us\n",media_ts,movie_ts,delta,dur_media/ (media_ts?media_ts:1));

    /* ---- AUDIO (best-effort): find ref audio trak + split gaps with Helix ---- */
    long NA=0, NAC=0; uint32_t aud_ts=16000, aud_movie_dur=0, aud_media_dur=0;
    long o_atrak=-1, at_sz=0;
    long o_atkhd=0,a_tkhd_sz=0,o_amdhd=0,a_mdhd_sz=0,o_ahdlr=0,a_hdlr_sz=0;
    long o_asmhd=0,a_smhd_sz=0,o_adinf=0,a_dinf_sz=0,o_astsd=0,a_stsd_sz=0;
#ifndef NO_AUDIO
    if(NG>0){
        ti=0;
        for(;;){ long to=box_nth(R,rms,rme,"trak",ti,&tsz_i,&thd_i); if(to<0) break;
                 char ht[5]; if(trak_hdlr(R,to,tsz_i,ht)==0 && !memcmp(ht,"soun",4)){o_atrak=to;at_sz=tsz_i;break;} ti++; }
    }
    if(o_atrak>0){
        long as=o_atrak+8, ae=o_atrak+at_sz;
        o_atkhd=box_find(R,as,ae,"tkhd",&a_tkhd_sz,&hd);
        o_amdhd=box_find(R,as,ae,"mdhd",&a_mdhd_sz,&hd);
        o_ahdlr=box_find(R,as,ae,"hdlr",&a_hdlr_sz,&hd);
        o_asmhd=box_find(R,as,ae,"smhd",&a_smhd_sz,&hd);
        o_adinf=box_find(R,as,ae,"dinf",&a_dinf_sz,&hd);
        o_astsd=box_find(R,as,ae,"stsd",&a_stsd_sz,&hd);
        if(o_atkhd<0||o_amdhd<0||o_ahdlr<0||o_asmhd<0||o_adinf<0||o_astsd<0 ||
           !timing_box(R,o_atkhd,a_tkhd_sz,32,40) || !timing_box(R,o_amdhd,a_mdhd_sz,28,36) ||
           a_stsd_sz<42){
            fprintf(stderr,"ref audio trak incomplete; recovering video only\n"); o_atrak=-1;
        }
    }
    if(o_atrak>0){
        long amp=o_amdhd+8; int amver=R[amp];
        aud_ts = amver==0 ? rd32_r(R,amp+12) : rd32_r(R,amp+20);
        if(aud_ts==0) aud_ts=16000;
        int ach = rd16_r(R, o_astsd+16+24);          /* mp4a sample-entry channelcount */
        if(ach<1||ach>2) ach=1;
        HAACDecoder h=AACInitDecoder();
        if(!h){ fprintf(stderr,"AACInitDecoder failed; video only\n"); o_atrak=-1; }
        else {
            AACFrameInfo fi; for(unsigned i=0;i<sizeof(fi);i++) ((char*)&fi)[i]=0;
            fi.nChans=ach; fi.sampRateCore=(int)aud_ts; fi.profile=AAC_PROFILE_LC;
            if(AACSetRawBlockParams(h,0,&fi)){ fprintf(stderr,"AACSetRawBlockParams failed; video only\n"); o_atrak=-1; }
            else {
                static short outbuf[AAC_MAX_NSAMPS*AAC_MAX_NCHANS];
                for(long gi=0; gi<NG && NA<MAXSAMP; gi++){
                    unsigned char *pp = D + g_off[gi];
                    int left = (int)g_len[gi];
                    uint32_t frames_here=0; long chunk_first=-1;
                    while(left>0 && NA<MAXSAMP){
                        long foff = pp - D;
                        int before=left;
                        int err=AACDecode(h,&pp,&left,outbuf);
                        int consumed=before-left;
                        if(err!=ERR_AAC_NONE || consumed<=0) break;  /* underflow/corrupt -> end chunk */
                        /* Each audio chunk is trailed by an unreferenced padding hole. Helix
                         * decodes its leading byte as a degenerate 1-byte element that still
                         * reports outputSamps=1024, so size is the only reliable discriminator:
                         * a real 1024-sample AAC-LC frame carries ICS/scalefactor/spectral
                         * syntax (here 218-315 B; spec cap 768 B / SCE). Anything tiny is the
                         * hole — stop this chunk (raw AAC can't resync past a bad frame). */
                        AACFrameInfo lfi; AACGetLastFrameInfo(h,&lfi);
                        if(g_dbg&&gi==0) fprintf(stderr,"  f n=%u consumed=%d outSamps=%d ch=%d sr=%d\n",frames_here,consumed,lfi.outputSamps,lfi.nChans,lfi.sampRateOut);
                        if(consumed<MIN_AAC_FRAME || consumed>MAX_AAC_FRAME) break;
                        if(lfi.outputSamps!=AAC_SAMPLES_PER_FRAME) break;
                        if(lfi.nChans!=ach || (uint32_t)lfi.sampRateOut!=aud_ts) break;
                        if(chunk_first<0) chunk_first=foff;
                        a_off[NA]=foff; a_sz[NA]=(uint32_t)consumed; NA++; frames_here++;
                    }
                    if(frames_here>0 && NAC<MAXGAP){ ac_off[NAC]=chunk_first; ac_n[NAC]=frames_here; NAC++; }
                    if(g_dbg) fprintf(stderr,"AGAP gi=%ld goff=%ld glen=%ld frames=%u first=%ld\n",gi,g_off[gi],g_len[gi],frames_here,chunk_first);
                }
                AACFreeDecoder(h);
            }
        }
        if(NA<1){ fprintf(stderr,"no audio frames decoded; video only\n"); o_atrak=-1; }
        else {
            aud_media_dur=(uint32_t)((uint64_t)NA*AAC_SAMPLES_PER_FRAME);
            aud_movie_dur=(uint32_t)((uint64_t)aud_media_dur*movie_ts/aud_ts);
            fprintf(stderr,"recovered %ld audio frames in %ld chunks (%u Hz, %dch)\n",NA,NAC,aud_ts,ach);
            /* Sync video to the reliable audio clock: same wall-clock span, evenly spaced.
             * The lost moov held exact per-frame deltas; the recorded rate varies with
             * exposure (often well below the configured max FPS), so the audio duration is
             * a far better basis than a fixed-FPS guess and keeps A/V in sync. */
            uint64_t span_media = (uint64_t)aud_media_dur * media_ts / aud_ts;  /* audio span in video ts */
            uint32_t nd = (uint32_t)(span_media / (uint64_t)(N>0?N:1));
            if(nd>0){
                delta=nd;
                dur_media=(uint32_t)((uint64_t)N*delta);
                dur_movie=(uint32_t)((uint64_t)dur_media*movie_ts/media_ts);
                fprintf(stderr,"video synced to audio clock: delta=%u dur=%us (%.1f fps)\n",
                        delta,dur_media/(media_ts?media_ts:1),(double)media_ts/delta);
            }
        }
    }
#endif

    /* ---- build moov ---- */
    long mv=ob_box_begin("moov");
      /* mvhd (copy + patch movie duration = max of video/audio) */
      { uint32_t md_dur = dur_movie>aud_movie_dur?dur_movie:aud_movie_dur;
        long at=OL; ob_bytes(R+o_mvhd,mvhd_sz); long pp=at+8; int v=OB[pp];
        long doff = v==0 ? pp+16 : pp+24; OB[doff]=md_dur>>24;OB[doff+1]=md_dur>>16;OB[doff+2]=md_dur>>8;OB[doff+3]=md_dur; }
      /* ---- VIDEO trak ---- */
      long tk=ob_box_begin("trak");
        { long at=OL; ob_bytes(R+o_tkhd,tkhd_sz); long pp=at+8; int v=OB[pp];
          long doff = v==0 ? pp+20 : pp+28; OB[doff]=dur_movie>>24;OB[doff+1]=dur_movie>>16;OB[doff+2]=dur_movie>>8;OB[doff+3]=dur_movie; }
        long md=ob_box_begin("mdia");
          { long at=OL; ob_bytes(R+o_mdhd,mdhd_sz); long pp=at+8; int v=OB[pp];
            long doff = v==0 ? pp+16 : pp+24; OB[doff]=dur_media>>24;OB[doff+1]=dur_media>>16;OB[doff+2]=dur_media>>8;OB[doff+3]=dur_media; }
          ob_bytes(R+o_hdlr,hdlr_sz);
          long mi=ob_box_begin("minf");
            ob_bytes(R+o_vmhd,vmhd_sz);
            ob_bytes(R+o_dinf,dinf_sz);
            long st=ob_box_begin("stbl");
              ob_bytes(R+o_stsd,stsd_sz);                      /* stsd (hvc1+hvcC) verbatim */
              { long a=ob_box_begin("stts"); ob_u32(0); ob_u32(1); ob_u32(N); ob_u32(delta); ob_box_end(a); }
              { long a=ob_box_begin("stsc"); ob_u32(0);
                long cntpos=OL; ob_u32(0); uint32_t ne=0; uint32_t lastn=0xffffffff;
                for(long i=0;i<NC;i++){ if(c_n[i]!=lastn){ ob_u32((uint32_t)i+1); ob_u32(c_n[i]); ob_u32(1); lastn=c_n[i]; ne++; } }
                OB[cntpos]=ne>>24;OB[cntpos+1]=ne>>16;OB[cntpos+2]=ne>>8;OB[cntpos+3]=ne; ob_box_end(a); }
              { long a=ob_box_begin("stsz"); ob_u32(0); ob_u32(0); ob_u32(N);
                for(long i=0;i<N;i++) ob_u32(s_sz[i]); ob_box_end(a); }
              { long a=ob_box_begin("stco"); ob_u32(0); ob_u32(NC);
                for(long i=0;i<NC;i++) ob_u32((uint32_t)c_off[i]); ob_box_end(a); }
              { long a=ob_box_begin("stss"); ob_u32(0); ob_u32(NK);
                for(long i=0;i<N;i++) if(s_key[i]) ob_u32((uint32_t)(i+1)); ob_box_end(a); }
            ob_box_end(st);
          ob_box_end(mi);
        ob_box_end(md);
      ob_box_end(tk);
      /* ---- AUDIO trak (only if we decoded frames) ---- */
      if(o_atrak>0 && NA>0){
        long atk=ob_box_begin("trak");
          { long at=OL; ob_bytes(R+o_atkhd,a_tkhd_sz); long pp=at+8; int v=OB[pp];
            long doff = v==0 ? pp+20 : pp+28; OB[doff]=aud_movie_dur>>24;OB[doff+1]=aud_movie_dur>>16;OB[doff+2]=aud_movie_dur>>8;OB[doff+3]=aud_movie_dur; }
          long amd=ob_box_begin("mdia");
            { long at=OL; ob_bytes(R+o_amdhd,a_mdhd_sz); long pp=at+8; int v=OB[pp];
              long doff = v==0 ? pp+16 : pp+24; OB[doff]=aud_media_dur>>24;OB[doff+1]=aud_media_dur>>16;OB[doff+2]=aud_media_dur>>8;OB[doff+3]=aud_media_dur; }
            ob_bytes(R+o_ahdlr,a_hdlr_sz);
            long ami=ob_box_begin("minf");
              ob_bytes(R+o_asmhd,a_smhd_sz);
              ob_bytes(R+o_adinf,a_dinf_sz);
              long ast=ob_box_begin("stbl");
                ob_bytes(R+o_astsd,a_stsd_sz);                 /* stsd (mp4a+esds) verbatim */
                { long a=ob_box_begin("stts"); ob_u32(0); ob_u32(1); ob_u32((uint32_t)NA); ob_u32(AAC_SAMPLES_PER_FRAME); ob_box_end(a); }
                { long a=ob_box_begin("stsc"); ob_u32(0);
                  long cntpos=OL; ob_u32(0); uint32_t ne=0; uint32_t lastn=0xffffffff;
                  for(long i=0;i<NAC;i++){ if(ac_n[i]!=lastn){ ob_u32((uint32_t)i+1); ob_u32(ac_n[i]); ob_u32(1); lastn=ac_n[i]; ne++; } }
                  OB[cntpos]=ne>>24;OB[cntpos+1]=ne>>16;OB[cntpos+2]=ne>>8;OB[cntpos+3]=ne; ob_box_end(a); }
                { long a=ob_box_begin("stsz"); ob_u32(0); ob_u32(0); ob_u32((uint32_t)NA);
                  for(long i=0;i<NA;i++) ob_u32(a_sz[i]); ob_box_end(a); }
                { long a=ob_box_begin("stco"); ob_u32(0); ob_u32((uint32_t)NAC);
                  for(long i=0;i<NAC;i++) ob_u32((uint32_t)ac_off[i]); ob_box_end(a); }
              ob_box_end(ast);
            ob_box_end(ami);
          ob_box_end(amd);
        ob_box_end(atk);
      }
    ob_box_end(mv);

    /* ---- finalize. The data that counts ends with the last indexed sample (video or
     * audio); anything after it is a frame cut off mid-write or the card's old contents.
     * The mdat is resized to end there and the file is truncated to it, so the repaired
     * file carries no stale bytes. The mdat bytes do not move, so stco stays valid. ---- */
    long dend = vend;
    for(long i=0;i<NA;i++){ long e=a_off[i]+a_sz[i]; if(e>dend) dend=e; }
    if(dend>md1) dend=md1;
    int in_hole = hole>0 && (OL==hole_sz || OL+8<=hole_sz);
    struct recovery_state state={.magic=RECOVERY_MAGIC,
        .atime_sec=st0.st_atim.tv_sec,.atime_nsec=st0.st_atim.tv_nsec,
        .mtime_sec=st0.st_mtim.tv_sec,.mtime_nsec=st0.st_mtim.tv_nsec,
        .mdat=mdat,.header=bhdr,.data_end=dend,.moov_at=in_hole?hole:dend,.moov_size=OL,
        .seconds=(uint32_t)(dur_media/media_ts)};
    char *target=recovery_name(argv[1],state.seconds,managed);
    if(!target){fprintf(stderr,"cannot derive final recording name; left source unchanged\n");return 3;}
    struct recovery_piece pieces[3];
    uint8_t mdat_len[8],skip[8];
    int count=recovery_pieces(&state,OB,pieces,mdat_len,skip);
    if(!count){fprintf(stderr,"cannot store rebuilt index plan\n");return 1;}
    recovery_digest(D,recovery_size(&state),pieces,count,state.digest);
    if(save_recovery(state_path,&state,OB)<0){perror("save recovery state");return 1;}
    munmap(D,(size_t)DLEN); munmap(R,(size_t)RLEN);
    int result=apply_recovery(argv[1],staged,target,state_path,&state,OB,&st0);
    if(!result)
        fprintf(stderr,"mdat=%ld bytes (dropped %ld bytes after the last sample); %s %ld-byte moov; recovery OK\n",
            dend-mdat,DLEN-dend,in_hole?"wrote into the front hole a":"appended a",OL);
    return result;
}
