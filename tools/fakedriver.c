/* Stand-in for the device's driver_sf3500.so so the display/sound paths run under QEMU: reads every byte of every frame. */
#include <stdio.h>
#include <string.h>
static unsigned long sum;
int video_drivers_init(void){ fprintf(stderr,"fakedriver: video init\n"); return 36; }
void video_driver_deinit(void){}
int video_driver_disp_frame(void *src,int w,int h,int pitch){
    static int n; const unsigned char *p=src; int y,x;
    if (w>640||h>480){ fprintf(stderr,"fakedriver: frame too large %dx%d\n",w,h); return -1; }
    for(y=0;y<h;y++) for(x=0;x<w*2;x++) sum+=p[y*pitch+x];
    if(++n<=3) fprintf(stderr,"fakedriver: frame %d %dx%d pitch %d ptr %p sum %lu\n",n,w,h,pitch,src,sum);
    return 0; }
int sound_driver_init(void*d,int r,int c){ fprintf(stderr,"fakedriver: sound init %d %d\n",r,c); return 0; }
int sound_driver_playframe(const void*b,int n){ static int k; const short*s=b; int i; for(i=0;i<n*2;i++) sum+=s[i]; (void)k; return n; }
int sound_driver_deinit(void){ return 0; }
