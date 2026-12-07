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
 * per-frame timing lives only in the lost moov, so constant-rate is the correct recovery.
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
#include <sys/stat.h> /* stat, futimens: keep the file's mtime */
#include <sys/wait.h>
#include <time.h>
#ifndef NO_AUDIO
#include "aacdec.h"
#endif

#define FPS 20
#define MAXSAMP 400000
#define MAXGAP  20000
#define AAC_SAMPLES_PER_FRAME 1024
#define MIN_AAC_FRAME 16     /* a content-bearing 1024-sample AAC-LC frame is never this small */
#define MAX_AAC_FRAME 768    /* spec cap: 6144 bits per SCE (768 bytes/channel) */
/* The walk resyncs across each audio chunk (raw AAC between video chunks: about 2 s of
 * 16 kHz audio, a few KB). A resync longer than this is not audio: it is the end of the
 * data actually written, followed by whatever the card's free space held before (old
 * recordings, which still contain valid-looking HEVC). Stop there instead of indexing them. */
#define MAX_RESYNC (256*1024)

static uint8_t *D; static long DLEN;
static uint32_t rd32_r(uint8_t*b,long p){return ((uint32_t)b[p]<<24)|((uint32_t)b[p+1]<<16)|((uint32_t)b[p+2]<<8)|b[p+3];}
static uint32_t rd32(long p){return rd32_r(D,p);}
static uint16_t rd16_r(uint8_t*b,long p){return (b[p]<<8)|b[p+1];}

/* HEVC NAL helpers (functions, not macros, to avoid name-collision bugs) */
static long g_md1; static long g_resync_stop=-1;
static int nal_header(long p){
    if(p+6>g_md1) return -1;
    uint8_t h=D[p+4];
    uint8_t h2=D[p+5];
    /* Raw AAC can resemble length-prefixed HEVC. The Duo 3's recording has one
     * base layer: reject forbidden_zero_bit, nonzero layer ID and zero
     * nuh_temporal_id_plus1 (the low three bits of the second byte). */
    if((h&0x81) || (h2&0xf8) || !(h2&7)) return -1;
    int t=(h>>1)&0x3f;
    return t<=40 ? t : -1;
}
static int valid_nal(long p, long *len){          /* returns NAL type, or -1 */
    int t=nal_header(p);
    if(t<0) return -1;
    long l=rd32(p);
    if(l<8||l>4000000||p+4+l>g_md1) return -1;
    *len=l; return t;
}
static int starts_au(long p, int t){
    /* A continuation slice cannot start a new picture. Parameter sets, AUDs
     * and prefix SEI go before a picture and can start its access unit. */
    if(t<0) return 0;
    if(t<=31) return (D[p+6]&0x80)!=0;
    return t==32 || t==33 || t==34 || t==35 || t==39;
}
static int truncated_continuation(long p){
    int t=nal_header(p);
    if(t<0 || t>31) return 0;
    long l=rd32(p);
    if(l<8 || l>4000000 || p+4+l<=g_md1) return 0;
    /* The visible length and header can describe a continuation even if power
     * cut before the first-slice bit. Discard the ambiguous final picture. */
    return p+6==g_md1 || !starts_au(p,t);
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

/* Keep transaction-owned files outside the recorder's namespace while writing.
 * The boot caller provides a prefix under its recovery directory on the card. */
#define RECOVERY_MAGIC UINT64_C(0x5245434d50343032)
struct recovery_state {
    uint64_t magic;
    int64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec;
    int64_t mdat, header, data_end, hole, hole_size;
    uint32_t seconds;
    uint8_t tail[32];
};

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

static int save_recovery(const char *path,const struct recovery_state *state){
    char *temp;
    if(asprintf(&temp,"%s.tmp.XXXXXX",path)<0){ errno=ENOMEM; return -1; }
    int fd=mkstemp(temp);
    if(fd<0){ free(temp); return -1; }
    int ok=write_at(fd,state,sizeof(*state),0)==0 && fsync(fd)==0
        && renameat2(AT_FDCWD,temp,AT_FDCWD,path,RENAME_NOREPLACE)==0 && syncfs(fd)==0;
    if(close(fd)<0) ok=0;
    if(!ok) unlink(temp);
    free(temp);
    return ok ? 0 : -1;
}

static int read_recovery(const char *path,struct recovery_state *state){
    int fd=open(path,O_RDONLY|O_NOFOLLOW);
    if(fd<0) return errno==ENOENT ? 0 : -1;
    struct stat st;
    int ok=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_size==sizeof(*state)
        && read(fd,state,sizeof(*state))==sizeof(*state) && state->magic==RECOVERY_MAGIC;
    close(fd);
    if(!ok){ errno=EINVAL; return -1; }
    return 1;
}

static int finish_recovery(int fd,const char *staged,const char *dest,
        const struct recovery_state *state){
    struct timespec ts[2]={{state->atime_sec,state->atime_nsec},
                           {state->mtime_sec,state->mtime_nsec}};
    /* Reintroduce the .mp4 name only after the complete index and old mtime
     * are durable. A killed worker leaves the staged file for the next boot. */
    if(futimens(fd,ts)<0 || fsync(fd)<0) return -1;
    if(renameat2(AT_FDCWD,staged,AT_FDCWD,dest,RENAME_NOREPLACE)<0) return -1;
    return syncfs(fd);
}

static int announce_recovery(const char *state_path,int keep_state,uint32_t seconds){
    if(!keep_state && unlink(state_path)<0){perror("remove completed recovery state");return 1;}
    printf("RECOVERED_DURATION_SEC=%u\n",seconds);
    return 0;
}

static int state_matches_file(const struct recovery_state *state,int fd,const struct stat *st){
    uint8_t tail[sizeof(state->tail)];
    return S_ISREG(st->st_mode) && state->mdat>=0 && state->data_end<=st->st_size
        && state->data_end>(int64_t)sizeof(tail) && state->mdat<state->data_end-(int64_t)sizeof(tail)
        && pread(fd,tail,sizeof(tail),state->data_end-sizeof(tail))==sizeof(tail)
        && !memcmp(tail,state->tail,sizeof(tail));
}

static int commit_recovered_name(const char *from,const char *to,const char *state_path){
    struct recovery_state state;
    if(read_recovery(state_path,&state)!=1){fprintf(stderr,"no completed recovery state\n");return 1;}
    int fd=open(from,O_RDONLY|O_NOFOLLOW);
    int rename_done=fd<0 && errno==ENOENT;
    if(rename_done) fd=open(to,O_RDONLY|O_NOFOLLOW);
    if(fd<0){perror("open recovered recording");return 1;}
    struct stat st;
    if(fstat(fd,&st)<0 || !state_matches_file(&state,fd,&st) ||
       st.st_mtim.tv_sec!=state.mtime_sec || st.st_mtim.tv_nsec!=state.mtime_nsec){
        fprintf(stderr,"filename recovery state does not match recording\n");return 1;
    }
    if((!rename_done && renameat2(AT_FDCWD,from,AT_FDCWD,to,RENAME_NOREPLACE)<0) || syncfs(fd)<0){
        perror("commit recovered filename");return 1;
    }
    /* Keep the retry record until the name itself is durable on the card. */
    if(unlink(state_path)<0 || close(fd)<0){perror("retire recovered filename state");return 1;}
    return 0;
}

static int valid_index(uint8_t *b,long size){
    long sz,hdr,movsz,movhdr;
    long moov=box_in(b,0,size,"moov",&movsz,&movhdr);
    long mdat=box_in(b,0,size,"mdat",&sz,&hdr);
    if(moov<0 || mdat<0 || sz>size-mdat) return 0;
    long end=moov+movsz;
    long mvhd=box_find(b,moov+movhdr,end,"mvhd",&sz,&hdr);
    if(mvhd<0 || sz<hdr+20) return 0;
    for(int i=0;;i++){
        long trsz,trhdr;
        long tr=box_nth(b,moov+movhdr,end,"trak",i,&trsz,&trhdr);
        if(tr<0) return 0;
        char type[5];
        if(trhdr!=8 || trak_hdlr(b,tr,trsz,type)<0 || strcmp(type,"vide")) continue;
        long end_tr=tr+trsz;
        return box_find(b,tr+8,end_tr,"stsd",&sz,&hdr)>=0 && sz>=hdr+8
            && box_find(b,tr+8,end_tr,"stsz",&sz,&hdr)>=0 && sz>=hdr+12
            && box_find(b,tr+8,end_tr,"stts",&sz,&hdr)>=0 && sz>=hdr+8;
    }
}

static int timing_box(uint8_t *b,long off,long size,long v0_size,long v1_size){
    if(off<0 || size<9 || rd32_r(b,off)==1) return 0;
    return (b[off+8]==0 && size>=v0_size) || (b[off+8]==1 && size>=v1_size);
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
    int status;
    for(;;){
        pid_t done=waitpid(child,&status,WNOHANG);
        if(done==child) return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
        if(done<0 && errno!=EINTR) return 125;
        if(clock_gettime(CLOCK_MONOTONIC,&now)<0 || now.tv_sec-start.tv_sec>seconds ||
           (now.tv_sec-start.tv_sec==seconds && now.tv_nsec>=start.tv_nsec)) break;
        nanosleep(&pause,NULL);
    }
    kill(-child,SIGKILL);
    kill(child,SIGKILL); /* safe while the parent still owns the unreaped child */
    int reaped=0;
    for(int i=0;i<20;i++){
        pid_t done;
        while((done=waitpid(-child,&status,WNOHANG))>0){ if(done==child) reaped=1; }
        if(reaped && kill(-child,0)<0 && errno==ESRCH) return 124;
        nanosleep(&pause,NULL);
    }
    fprintf(stderr,"worker group still present after timeout; filesystem release unverified\n");
    return 125;
}

int main(int argc,char**argv){
    if(argc>=4 && !strcmp(argv[1],"--watch-worker")) return run_watchdog(argv[2],argv+3);
    if(argc==5 && !strcmp(argv[1],"--commit-name")) return commit_recovered_name(argv[2],argv[3],argv[4]);
    if(argc==3 && !strcmp(argv[1],"--pending-duration")){
        struct recovery_state pending;
        if(read_recovery(argv[2],&pending)!=1) return 1;
        return announce_recovery(argv[2],1,pending.seconds);
    }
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
    int keep_state=prefix!=NULL;
    if(!prefix) prefix=argv[1];
    char *staged=NULL,*state_path=NULL;
    struct recovery_state state={0};
    int pending=0,use_stage=0;
    if(!probe && !index_only){
        if(asprintf(&staged,"%s.recovering",prefix)<0 ||
           asprintf(&state_path,"%s.recover-state",prefix)<0){perror("recovery paths");return 1;}
        pending=read_recovery(state_path,&state);
        if(pending<0){perror("read recovery state");return 1;}
        struct stat entry;
        use_stage=lstat(staged,&entry)==0;
        if(use_stage && (!pending || lstat(argv[1],&entry)==0)){
            fprintf(stderr,"recovery staging conflict; both paths left alone\n");return 1;
        }
    }
    /* mmap the orphan (demand-paged). Segments are ~790 MB but the camera has
     * ~240 MB RAM and no swap, so malloc+fread would OOM; mmap keeps only the
     * pages the NAL walk touches resident (clean, file-backed, reclaimable). */
    int fd=open(use_stage?staged:argv[1],O_RDONLY|O_NOFOLLOW); if(fd<0){perror("orphan");return 1;}
    struct stat st0;
    if(fstat(fd,&st0)<0 || !S_ISREG(st0.st_mode) || st0.st_size<8){
        fprintf(stderr,"invalid recording input\n");close(fd);return 3;
    }
    if(pending && !state_matches_file(&state,fd,&st0)){
        fprintf(stderr,"recovery state does not match recording data\n");close(fd);return 1;
    }
    DLEN=st0.st_size;
    D=mmap(NULL,(size_t)DLEN,PROT_READ,MAP_PRIVATE,fd,0); close(fd);
    if(D==MAP_FAILED){perror("mmap orphan");return 1;}

    long bsz,bhdr;
    int has_moov=valid_index(D,DLEN);
    if(index_only) return has_moov?2:3;
    if(pending && has_moov){
        if(use_stage){
            fd=open(staged,O_RDWR|O_NOFOLLOW);
            if(fd<0 || finish_recovery(fd,staged,argv[1],&state)<0){perror("publish completed recovery");return 1;}
            if(close(fd)<0){perror("close completed recovery");return 1;}
        }
        return announce_recovery(state_path,keep_state,state.seconds);
    }
    if(has_moov && !probe){ fprintf(stderr,"already has moov; skip\n"); return 2; }
    if(pending && (state.mdat<0 || state.mdat>DLEN-8 ||
       (state.header!=8 && state.header!=16) || state.data_end<state.mdat+state.header ||
       state.data_end>DLEN || state.hole_size<0 || state.hole_size>state.mdat ||
       (state.hole!=-1 && (state.hole<=0 || state.hole!=state.mdat-state.hole_size)))){
        fprintf(stderr,"recovery state does not match recording bounds\n");return 1;
    }
    long mdat;
    if(pending){ mdat=state.mdat; bhdr=state.header; bsz=state.data_end-mdat; }
    else mdat=box_in(D,0,DLEN,"mdat",&bsz,&bhdr);
    if(mdat<0){ fprintf(stderr,"PROBE size=%ld moov=%d mdat=none\n",DLEN,has_moov); fprintf(stderr,"no mdat\n"); return 3; }   /* unrecoverable */
    long mdat_declared=bsz;
    long md0=mdat+bhdr, md1=bsz<=DLEN-mdat?mdat+bsz:DLEN;
    /* Without a moov the declared mdat size is not a record of what was written (it can be
     * a placeholder), so walk to the end of the file; the walk itself finds where the
     * frame data stops. */
    if(!has_moov && !pending) md1=DLEN;
    /* the front hole: ftyp, then skip/free boxes (a repair stopped mid-write leaves a
     * 'free' box in front of the 'skip'), then the mdat */
    long hole=-1, hole_sz=0;
    if(pending){ hole=state.hole; hole_sz=state.hole_size; }
    else { long fsz,fhd; long ft=box_in(D,0,DLEN,"ftyp",&fsz,&fhd);
      if(ft==0 && fsz>=8 && fsz+8<=mdat){ long h=fsz;
        while(h+8<=mdat){ long hs=rd32(h);
          if(hs<8 || (memcmp(D+h+4,"skip",4) && memcmp(D+h+4,"free",4))) break;
          h+=hs; }
        if(h==mdat){ hole=fsz; hole_sz=mdat-fsz; } } }
    g_md1=md1;

    /* ---- conservative video walk (records audio gaps as a side effect) ---- */
    long N=0, NC=0, NG=0; long cur_coff=-1; uint32_t cur_cn=0;
    long p=md0;
    while(p+8<=md1){
        long ln; int t=valid_nal(p,&ln);
        if(starts_au(p,t)){
            long au_off=p; uint32_t au_sz=ln+4; uint8_t is_key=(t>=16&&t<=23)?1:0; p+=4+ln;
            while(p+8<=md1){
                long ln2; int t2=valid_nal(p,&ln2);
                if(t2<0) break;
                if(starts_au(p,t2)) break;
                au_sz+=ln2+4; if(t2>=16&&t2<=23) is_key=1; p+=4+ln2;
            }
            /* A power cut may leave the first slice intact and truncate the
             * next slice of the same picture. Do not index that partial frame. */
            if(truncated_continuation(p)) break;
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
    long mdat_content = dend - mdat;
    if(!pending){
        if(mdat_content<=(long)sizeof(state.tail)){
            fprintf(stderr,"recovered media extent is too short\n");return 3;
        }
        state=(struct recovery_state){.magic=RECOVERY_MAGIC,
            .atime_sec=st0.st_atim.tv_sec,.atime_nsec=st0.st_atim.tv_nsec,
            .mtime_sec=st0.st_mtim.tv_sec,.mtime_nsec=st0.st_mtim.tv_nsec,
            .mdat=mdat,.header=bhdr,.data_end=dend,.hole=hole,.hole_size=hole_sz,
            .seconds=(uint32_t)(dur_media/media_ts)};
        memcpy(state.tail,D+dend-sizeof(state.tail),sizeof(state.tail));
        if(save_recovery(state_path,&state)<0){perror("save recovery state");return 1;}
    }
    munmap(D,(size_t)DLEN); D=NULL; munmap(R,(size_t)RLEN);  /* release before the in-place write */
    if(!use_stage && renameat2(AT_FDCWD,argv[1],AT_FDCWD,staged,RENAME_NOREPLACE)<0){
        perror("stage recording");return 1;
    }
    fd=open(staged,O_RDWR|O_NOFOLLOW);
    if(fd<0){perror("open staged recording");return 1;}
    if(syncfs(fd)<0){perror("persist staged pathname");return 1;}

    /* The journal provides the original data coordinates after a second cut.
     * Install the residual skip header before shortening the original hole,
     * then stage the index as free until its bytes and the new extent persist. */
    memcpy(OB+4,"free",4);
    int in_hole = hole>0 && (OL==hole_sz || OL+8<=hole_sz);
    long moov_at = in_hole ? hole : dend;
    if(in_hole && OL<hole_sz){
        long rest=hole_sz-OL;
        uint8_t sk[8]={(uint8_t)(rest>>24),(uint8_t)(rest>>16),(uint8_t)(rest>>8),(uint8_t)rest,'s','k','i','p'};
        if(write_at(fd,sk,sizeof(sk),moov_at+OL)<0 || fsync(fd)<0){perror("persist residual skip");return 1;}
    }
    if(bhdr==8){
        if((uint64_t)mdat_content>UINT32_MAX){fprintf(stderr,"mdat exceeds its 32-bit box header\n");return 1;}
        uint8_t hb[4]={(uint8_t)(mdat_content>>24),(uint8_t)(mdat_content>>16),(uint8_t)(mdat_content>>8),(uint8_t)mdat_content};
        if(write_at(fd,hb,sizeof(hb),mdat)<0){perror("resize mdat");return 1;}
    } else { /* 64-bit largesize at mdat+8 (size field == 1) */
        uint8_t hb[8]; uint64_t v=(uint64_t)mdat_content;
        for(int i=0;i<8;i++) hb[i]=(uint8_t)(v>>(56-8*i));
        if(write_at(fd,hb,sizeof(hb),mdat+8)<0){perror("resize extended mdat");return 1;}
    }
    if(write_at(fd,OB,OL,moov_at)<0 || ftruncate(fd,in_hole?dend:dend+OL)<0 || fsync(fd)<0){
        perror("persist staged media extent and index");return 1;
    }
    if(write_at(fd,"moov",4,moov_at+4)<0 || finish_recovery(fd,staged,argv[1],&state)<0){
        perror("publish staged recovery");return 1;
    }
    if(close(fd)<0){perror("close recovered recording");return 1;}
    fprintf(stderr,"mdat=%ld bytes (dropped %ld bytes after the last sample); %s %ld-byte moov; recovery OK\n",
            mdat_content,DLEN-dend,in_hole?"wrote into the front hole a":"appended a",OL);
    return announce_recovery(state_path,keep_state,state.seconds);
}
