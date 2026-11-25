/* Exercise the real PID1 staging path with filesystem/syscall boundaries mocked.
 * Does not mount, chroot, reboot or execute a service on the host. */
#define _GNU_SOURCE
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#define main embedded_init_main
#include "../../../user/init.c"
#undef main
static jmp_buf entered;
static char fixture[1024];static unsigned mounts,chroots;
static const char *mapped(const char *path,char *out) {
 assert(path[0]=='/');snprintf(out,2048,"%s%s",fixture,path);return out;
}
int __real_access(const char *,int);
int __wrap_access(const char *p,int mode){char b[2048];return __real_access(mapped(p,b),mode);}
int __real_open(const char *,int,...);
int __wrap_open(const char *p,int flags,...){char b[2048];mode_t m=0;if(flags&O_CREAT){va_list a;va_start(a,flags);m=va_arg(a,int);va_end(a);}return __real_open(mapped(p,b),flags,m);}
int __real_mkdir(const char *,mode_t);
int __wrap_mkdir(const char *p,mode_t m){char b[2048];return __real_mkdir(mapped(p,b),m);}
int __wrap_mount(const char *source,const char *target,const char *type,unsigned long flags,const void *data){assert(!strcmp(source,"tmpfs")&&!strcmp(target,"/extra/a20")&&!strcmp(type,"tmpfs")&&!flags&&!data);mounts++;return 0;}
int __wrap_chdir(const char *p){assert(!strcmp(p,"/extra"));return 0;}
int __wrap_chroot(const char *p){assert(!strcmp(p,"/extra"));chroots++;return 0;}
int __real_symlink(const char *,const char *);
int __wrap_symlink(const char *source,const char *dest){char b[2048];return __real_symlink(source,mapped(dest,b));}
int __wrap_execve(const char *path,char *const argv[],char *const envp[]){assert(!strcmp(path,"/sbin/init")&&!strcmp(argv[0],path)&&!argv[1]&&envp[0]);longjmp(entered,1);}
int __wrap_reboot(int command){(void)command;assert(!"unexpected reboot");return -1;}
static void write_fixture(const char *path,const char *text,mode_t mode){int fd=__wrap_open(path,O_WRONLY|O_CREAT|O_TRUNC,mode);assert(fd>=0);assert(write(fd,text,strlen(text))==(ssize_t)strlen(text));close(fd);}
int main(int argc,char **argv) {
 assert(argc==3);snprintf(fixture,sizeof(fixture),"%s",argv[1]);
 __wrap_mkdir("/bin",0755);__wrap_mkdir("/extra",0755);__wrap_mkdir("/extra/etc",0755);
 __wrap_mkdir("/extra/usr",0755);__wrap_mkdir("/extra/usr/local",0755);__wrap_mkdir("/extra/usr/local/bin",0755);
 __wrap_mkdir("/extra/usr/share",0755);__wrap_mkdir("/extra/usr/share/applications",0755);__wrap_mkdir("/extra/root",0755);
 write_fixture("/extra/etc/a20-openrc","enabled",0644);
 const char *files[]={argv[2],"wifi","wifi-dhcp",!strcmp(argv[2],"wcn7850d")?"wcn7850-notices":"rtw89-notices","wifi-gui","wifi_backend.py","wifi_portal.py","a20-wifi.desktop"};
 for(unsigned n=0;n<sizeof(files)/sizeof(*files);n++){char p[128];snprintf(p,sizeof(p),"/bin/%s",files[n]);write_fixture(p,files[n],0755);}
 if(!setjmp(entered))enter_distro_rootfs();
 assert(mounts==1 && chroots==1);
 for(unsigned n=0;n<sizeof(files)/sizeof(*files);n++) {
  char p[128],value[128]={0};snprintf(p,sizeof(p),"/extra/a20/%s",files[n]);int fd=__wrap_open(p,O_RDONLY);assert(fd>=0);assert(read(fd,value,sizeof(value)-1)==(ssize_t)strlen(files[n]));close(fd);assert(!strcmp(value,files[n]));
 }
 if(!strcmp(argv[2],"wcn7850d"))assert(__wrap_access("/extra/a20/rtw89d",F_OK)<0);
 else assert(__wrap_access("/extra/a20/wcn7850d",F_OK)<0);
 puts("PASS: actual PID1 copies selected Wi-Fi service, CLI, notices and desktop tools before entering managed distro init");
}
