/* Production AES DMA must not drop unrelated writes at legacy boot addresses,
 * and custom-key requests must encrypt/decrypt a stream split into segments the
 * way 3.1.3's AppleS5L8900XAES feeds them (IRQ 0x27, GO=3), blocks straddling
 * segment boundaries included. With aes-uid=engine, UID and short GID
 * operations run through the engine with stand-in keys. A key type that names
 * no key transforms nothing.
 *
 * SLICE include/hw/arm/ipod_touch_aes.h define AES_|key_uid|key_gid_standin
 * SLICE include/hw/arm/ipod_touch_aes.h typedef AESKeyType IPodTouchAESState
 * SLICE hw/arm/ipod_touch_aes.c range #define IT_AES_DMA_CHUNK | static const MemoryRegionOps aes_ops
 * PKG openssl
 * CFLAGS -Wno-deprecated-declarations
 */
#include <assert.h>
#define trace_event_get_state_backends(id) 0
#define TRACE_PRINTF(fn, ...) do { if (0) printf(__VA_ARGS__); } while (0)
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/aes.h>
typedef int SysBusDevice, MemoryRegion;
typedef uint64_t hwaddr;
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define MIN(a,b) ((a)<(b)?(a):(b))
#define IT_SIZE(name,value,max) MIN(value,max)
#define g_malloc dma_alloc
static void *dma_alloc(size_t n) {assert(n<=65536);return malloc(n);}
#define g_free free
#define error_report(...) fprintf(stderr,__VA_ARGS__)
typedef int qemu_irq;
static int irq_level;
static void qemu_set_irq(qemu_irq i,int level) {irq_level=level;}
static uint8_t input[256], output[256];
static uint8_t *flat;        /* segmented checks: guest memory, addressed directly */
static unsigned writes;
static void cpu_physical_memory_read(hwaddr a,void *p,size_t n) {if(flat){memcpy(p,flat+a,n);return;}assert(n<=sizeof(input));memcpy(p,input,n);}
static void cpu_physical_memory_write(hwaddr a,const void *p,size_t n) {if(flat){memcpy(flat+a,p,n);return;}assert(n<=sizeof(output));writes++;memcpy(output,p,n);}
#define bswap32 __builtin_bswap32
#include "slice.h"

static void check(unsigned address,unsigned type,unsigned length,bool inplace,bool preserve) {
 IPodTouchAESState s={.keytype=type,.insize=length,.inaddr=inplace?address:0x1000,.outaddr=address};
 uint8_t key[16]={0}, iv[16]={0}, plain[256];AES_KEY enc;
 for(unsigned i=0;i<length;i++)plain[i]=i+1;
 if(type==AESUID)memcpy(key,key_uid,16);
 assert(!AES_set_encrypt_key(key,128,&enc));
 AES_cbc_encrypt(plain,input,length,&enc,iv,AES_ENCRYPT);
 writes=0;memset(output,0xcc,sizeof(output));
 ipod_touch_aes_write(&s,AES_GO,1,4);
 assert(writes==!preserve && s.outsize==length && s.status==15);
 if(!preserve)assert(!memcmp(output,plain,length));
}
#define W(o,v) ipod_touch_aes_write(&s,(o),(v),4)
/* One request the way the kernel's multi-segment path issues it. */
static void stream(bool enc, const uint8_t *key, const uint8_t *iv, unsigned total,
                   const unsigned *inseg, const unsigned *outseg, unsigned in_base, unsigned out_base) {
 IPodTouchAESState s={0};
 unsigned in_i=0,out_i=0,in_off=in_base,out_off=out_base;
 s.status=0xf;                                   /* left over from a polled request */
 W(AES_UNKREG0,1);W(AES_UNKREG0,0);W(AES_CONTROL,1);
 assert(!irq_level);                             /* the reset cleared it */
 W(AES_IRQEN,7);assert(!irq_level);
 for(int i=0;i<4;i++)W(AES_KEY_REG+0x10+4*i,((const uint32_t*)key)[i]);
 W(AES_TYPE,0);W(AES_KEYLEN,enc?0xf:0xe);
 for(int i=0;i<4;i++)W(AES_IV_REG+4*i,((const uint32_t*)iv)[i]);
 W(AES_INSIZE,total);W(AES_SIZE3,total);
 W(AES_OUTADDR,in_off);W(AES_AUXSIZE,inseg[0]);in_off+=inseg[in_i++];
 W(AES_INADDR,out_off);W(AES_OUTSIZE,outseg[0]);out_off+=outseg[out_i++];
 W(AES_GO,1);
 for(int guard=0;;guard++){
  assert(guard<100 && irq_level);
  unsigned st=ipod_touch_aes_read(&s,AES_STATUS,4),ack=st&7;
  if(st&AES_ST_DONE){W(AES_STATUS,ack);assert(!irq_level);break;}
  if(st&AES_ST_NEED_IN){assert(inseg[in_i]);W(AES_OUTADDR,in_off);W(AES_AUXSIZE,inseg[in_i]);in_off+=inseg[in_i++];}
  if(st&AES_ST_NEED_OUT){assert(outseg[out_i]);W(AES_INADDR,out_off);W(AES_OUTSIZE,outseg[out_i]);out_off+=outseg[out_i++];}
  W(AES_STATUS,ack);assert(!irq_level);W(AES_GO,3);
 }
}
static void segmented(void) {
 enum{N=8192+48};
 static uint8_t mem[0x10000];
 uint8_t key[16],iv[16],ref[N],iv2[16];AES_KEY k;
 const unsigned in1[]={4093,3,4096-3,N-8192+6,0},out1[]={100,4000,4000,N-8100,0};
 const unsigned in2[]={N,0},out2[]={17,15,N-32,0};
 for(int i=0;i<16;i++){key[i]=i*7+1;iv[i]=i*3+5;}
 for(int i=0;i<N;i++)mem[0x100+i]=(uint8_t)(i*31+7);
 flat=mem;
 stream(true,key,iv,N,in1,out1,0x100,0x4100);
 memcpy(iv2,iv,16);AES_set_encrypt_key(key,128,&k);AES_cbc_encrypt(mem+0x100,ref,N,&k,iv2,AES_ENCRYPT);
 assert(!memcmp(mem+0x4100,ref,N));
 stream(false,key,iv,N,in2,out2,0x4100,0x8100);
 assert(!memcmp(mem+0x8100,mem+0x100,N));
 flat=NULL;
 puts("PASS: segmented custom-key encrypt/decrypt matches OpenSSL across straddling blocks");
}
/* aes-uid=engine: a UID (or short GID) encrypt as the 4.x kernel issues it -- seed at 0x28, result at
   0x20 -- comes out as AES with the stand-in key, where the legacy path left the output untouched. */
static void engine(void) {
 static uint8_t mem[0x1000];
 const uint8_t seed[16]={1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1};
 for(int t=0;t<2;t++){
  uint8_t ref[16];AES_KEY k;
  AES_set_encrypt_key(t?key_gid_standin:key_uid,128,&k);AES_encrypt(seed,ref,&k);
  memset(mem,0,sizeof(mem));memcpy(mem+0x100,seed,16);flat=mem;
  ipod_touch_aes_set_uid_engine(true);
  IPodTouchAESState s={.keytype=t?AESGID:AESUID,.operation=0xf,.insize=16,.outaddr=0x100,.inaddr=0x200};
  ipod_touch_aes_write(&s,AES_GO,1,4);
  assert(!memcmp(mem+0x200,ref,16)&&!memcmp(mem+0x100,seed,16)&&s.status==15);
  ipod_touch_aes_set_uid_engine(false);flat=NULL;
 }
 puts("PASS: aes-uid=engine UID and short-GID operations match OpenSSL with the stand-in keys");
}
/* aes-uid=hardware: 0x14 reads back, so iBoot's read-modify-write of the mode (7E18: 6, read | 1, read, read | 8)
   keeps the encrypt bit and its UID derivation encrypts; with engine alone 0x14 reads 0 and it decrypts. */
static void mode_readback(void) {
 static uint8_t mem[0x1000];
 const uint8_t seed[16]={0xdb,0x1f,0x5b,0x33,0x60,0x6c,0x5f,0x1c,0x19,0x34,0xaa,0x66,0x58,0x9c,0x06,0x61};
 for(int hw=0;hw<2;hw++){
  uint8_t ref[16];AES_KEY k;
  if(hw){AES_set_encrypt_key(key_uid,128,&k);AES_encrypt(seed,ref,&k);}
  else{AES_set_decrypt_key(key_uid,128,&k);AES_decrypt(seed,ref,&k);}
  memset(mem,0,sizeof(mem));memcpy(mem+0x100,seed,16);flat=mem;
  ipod_touch_aes_set_uid_engine(true);ipod_touch_aes_set_mode_readback(hw);
  IPodTouchAESState s={.keytype=AESUID,.insize=16,.outaddr=0x100,.inaddr=0x200};
  W(AES_KEYLEN,6);
  W(AES_KEYLEN,ipod_touch_aes_read(&s,AES_KEYLEN,4)|1);
  W(AES_KEYLEN,ipod_touch_aes_read(&s,AES_KEYLEN,4));
  W(AES_KEYLEN,ipod_touch_aes_read(&s,AES_KEYLEN,4)|8);
  assert(ipod_touch_aes_read(&s,AES_KEYLEN,4)==(hw?0xfu:0));
  W(AES_GO,1);
  assert(!memcmp(mem+0x200,ref,16)&&s.status==15);
  ipod_touch_aes_set_uid_engine(false);ipod_touch_aes_set_mode_readback(false);flat=NULL;
 }
 puts("PASS: aes-uid=hardware reads the mode back and iBoot's UID derivation encrypts; engine alone decrypts");
}

/* Stock iBSS uses a single request larger than the former 16 MiB guard.
   Compare all bytes, including the plain final tail, with independent CBC. */
static void restore_size(void) {
 IPodTouchAESState length={0};
 ipod_touch_aes_write(&length,AES_INSIZE,UINT32_MAX,4);
 assert(length.insize==UINT32_MAX);
 const unsigned n=0x1824000+7, src=0x100, dst=src+n+0x100;
 uint8_t *mem=calloc(1,dst+n), *ref=malloc(n), key[16]={0}, iv[16]={0};
 AES_KEY k;
 for(unsigned i=0;i<n;i++)mem[src+i]=(uint8_t)(i*31+(i>>19));
 AES_set_encrypt_key(key,128,&k);
 AES_cbc_encrypt(mem+src,ref,n&~15u,&k,iv,AES_ENCRYPT);
 memcpy(ref+(n&~15u),mem+src+(n&~15u),n&15u);
 flat=mem;
 IPodTouchAESState s={.operation=0xf,.outaddr=src,.inaddr=dst};
 W(AES_INSIZE,n);W(AES_GO,1);
 assert(s.insize==n && s.status==15 && !memcmp(mem+dst,ref,n));
 memset(&s,0,sizeof(s));s.operation=0xe;s.outaddr=dst;s.inaddr=src;
 W(AES_INSIZE,n);W(AES_GO,1);
 for(unsigned i=0;i<n;i++)assert(mem[src+i]==(uint8_t)(i*31+(i>>19)));
 /* The retained legacy UID convention also uses bounded DMA storage. */
 memset(iv,0,sizeof(iv));AES_set_encrypt_key(key_uid,128,&k);
 AES_cbc_encrypt(mem+src,ref,n&~15u,&k,iv,AES_ENCRYPT);
 memcpy(ref+(n&~15u),mem+src+(n&~15u),n&15u);
 memcpy(mem+dst,ref,n);
 memset(&s,0,sizeof(s));s.keytype=AESUID;s.inaddr=dst;s.outaddr=src;
 W(AES_INSIZE,n);W(AES_GO,1);
 for(unsigned i=0;i<n;i++)assert(mem[src+i]==(uint8_t)(i*31+(i>>19)));
 flat=NULL;free(mem);free(ref);
 puts("PASS: complete restore-sized CBC encrypt/decrypt beyond 16 MiB with partial tail");
}
/* A key or IV write replaces the word (or the bytes it covers). */
static void registers(void) {
 /* the 1G iBoot's pattern: the IV first, a byte per 32-bit write, then the reset pulse, then the key the same way */
 static const uint32_t iv[4]={0x41705d11,0x6f984b82,0x9c6c99bb,0xa5f17869}, key[4]={0x0e0000ea,0x18f09fe5,0x18f09fe5,0x18f09fe5};
 IPodTouchAESState s={0};
 for(int w=0;w<4;w++)for(int b=3;b>=0;b--)W(AES_IV_REG+4*w,iv[w]&(0xffu<<(8*b)));
 W(AES_UNKREG0,1);W(AES_UNKREG0,0);
 for(int w=0;w<4;w++)for(int b=3;b>=0;b--)W(AES_KEY_REG+0x10+4*w,key[w]&(0xffu<<(8*b)));
 for(int w=0;w<4;w++)assert(s.ivec[w]==iv[w]&&s.custkey[4+w]==key[w]);
 /* byte and halfword writes land in their lanes */
 IPodTouchAESState t={0};
 ipod_touch_aes_write(&t,AES_IV_REG+5,0xab,1);ipod_touch_aes_write(&t,AES_IV_REG+6,0x1234,2);
 assert(t.ivec[1]==0x1234ab00);
}
/* An img3 iBoot on the S5L8900 (2.x on), and its kernel: plain physical addresses below the 1.x bus alias, KEYLEN read
 * back and changed a field at a time (iBoot-636's setters: 6, the direction, the key size, the chaining bit), the
 * custom key at the end of the key bank with key and IV words in register byte order, the UID encrypting under key_uid. */
static uint8_t s5l8900_mem[0x1000];
static void s5l8900_request(IPodTouchAESState *p, unsigned start, unsigned startv, const uint8_t *key, unsigned bytes,
                            const uint8_t *iv, bool enc, unsigned len) {
 IPodTouchAESState s=*p;
 W(AES_UNKREG0,1);W(AES_UNKREG0,0);W(AES_TYPE,AESCustom);
 W(AES_KEYLEN,6);W(AES_KEYLEN,(ipod_touch_aes_read(&s,AES_KEYLEN,4)&~1)|enc);
 W(AES_KEYLEN,(ipod_touch_aes_read(&s,AES_KEYLEN,4)&~0x30)|(bytes-16)/8<<4);
 W(AES_KEYLEN,(ipod_touch_aes_read(&s,AES_KEYLEN,4)&~8)|8);
 for(unsigned i=0;i<bytes;i+=4)W(AES_KEY_REG+AES_KEYSIZE-bytes+i,(uint32_t)key[i]<<24|key[i+1]<<16|key[i+2]<<8|key[i+3]);
 for(unsigned i=0;i<16;i+=4)W(AES_IV_REG+i,(uint32_t)iv[i]<<24|iv[i+1]<<16|iv[i+2]<<8|iv[i+3]);
 W(AES_OUTADDR,0x100);W(AES_INADDR,0x200);W(AES_INSIZE,len);W(start,startv);      /* read at 0x28, written at 0x20 */
 assert(ipod_touch_aes_read(&s,AES_STATUS,4)==0xf && !ipod_touch_aes_read(&s,AES_INSIZE,4));
 *p=s;
}
static void s5l8900_img3(void) {
 uint8_t *mem=flat=s5l8900_mem;
 uint8_t key[32], plain[32], cipher[32], ivc[16]; AES_KEY k;
 const uint8_t iv[16]={16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1};
 for(int i=0;i<32;i++){plain[i]=0x40+i;key[i]=i+1;}
 IPodTouchAESState s={.s5l8900_compat=true,.s5l8900_img3=true,.addr_offset=0x80000000};
 for(unsigned bytes=16;bytes<=32;bytes+=8) {
  memcpy(ivc,iv,16);AES_set_encrypt_key(key,bytes*8,&k);AES_cbc_encrypt(plain,cipher,32,&k,ivc,AES_ENCRYPT);
  memcpy(mem+0x100,plain,32);s5l8900_request(&s,AES_GO,1,key,bytes,iv,true,32);
  assert(!memcmp(mem+0x200,cipher,32) && !memcmp(mem+0x100,plain,32));memcpy(mem+0x100,cipher,32);
  /* 3.0's iBoot-596 starts the same request at 0x70, then waits for a status and for INSIZE to read 0. */
  s5l8900_request(&s,0x70,2,key,bytes,iv,false,32);assert(!memcmp(mem+0x200,plain,32));
 }
 W(AES_INADDR,0x80000200);assert(s.inaddr==0x200);            /* 1.x's alias still maps down */
 IPodTouchAESState u={.s5l8900_compat=true,.s5l8900_img3=true,.keytype=AESUID,.insize=16,.inaddr=0x300,.outaddr=0x300,.operation=0xf};
 uint8_t kdf[16]={0xdb,0x1f,0x5b,0x33,0x60,0x6c,0x5f,0x1c,0x19,0x34,0xaa,0x66,0x58,0x9c,0x06,0x61}, want[16], z[16]={0};
 memcpy(mem+0x300,kdf,16);AES_set_encrypt_key(key_uid,128,&k);AES_cbc_encrypt(kdf,want,16,&k,z,AES_ENCRYPT);
 ipod_touch_aes_write(&u,AES_GO,1,4);assert(!memcmp(mem+0x300,want,16));
 flat=NULL;
}
int main(void) {
 s5l8900_img3();
 registers();
 segmented();
 restore_size();
 unsigned addresses[]={0x220100ac,0x0bf08468,0x0fb9bcdc};
 for(unsigned i=0;i<3;i++) {
  check(addresses[i],AESCustom,128,true,true);
  check(addresses[i],AESCustom,16,true,false);
  check(addresses[i],AESCustom,128,false,false);
  check(addresses[i],AESUID,128,true,false);
 }
 check(0x0ff290ac,AESCustom,128,true,false);
 engine();
 mode_readback();
 { /* A key type that names no key, on the schedule a reset (or a resume) leaves: all zero, which AES_cbc_encrypt
    * ran on past the key and off the heap. It completes without a transfer. */
  IPodTouchAESState s={.keytype=3,.insize=16,.inaddr=0x1000,.outaddr=0x2000};
  writes=0;
  ipod_touch_aes_write(&s,AES_GO,1,4);
  assert(!writes && s.outsize==16 && s.status==15);
 }
 puts("PASS: three narrowly preserved boot payloads; unrelated size, source, UID and fourth custom operation decrypt correctly");
}
