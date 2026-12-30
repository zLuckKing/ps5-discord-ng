#include "socks5.h"
#include "stream_log.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CFG_PATH "/data/discord-ng/socks5.cfg"
static socks5_config_t g_cfg;
static int g_loaded;
static void load_cfg(void) {
 if (g_loaded) return; g_loaded=1; memset(&g_cfg,0,sizeof(g_cfg)); g_cfg.fallback_direct=1;
 FILE *f=fopen(CFG_PATH,"r"); if(!f)return;
 int en=0,fb=1,port=0; char host[128]={0},user[128]={0},pass[128]={0};
 if(fscanf(f,"%d %d %127s %d %127s %127s",&en,&fb,host,&port,user,pass)>=4){
  g_cfg.enabled=en!=0; g_cfg.fallback_direct=fb!=0; snprintf(g_cfg.host,sizeof(g_cfg.host),"%s",host);
  if(port>0&&port<65536)g_cfg.port=(uint16_t)port;
  snprintf(g_cfg.username,sizeof(g_cfg.username),"%s",strcmp(user,"-")==0?"":user); snprintf(g_cfg.password,sizeof(g_cfg.password),"%s",strcmp(pass,"-")==0?"":pass);
 } fclose(f);
}
void socks5_config_get(socks5_config_t *o){if(!o)return;load_cfg();*o=g_cfg;}
int socks5_config_set(const socks5_config_t *c){
 if(!c || !c->host[0] || c->port==0 || strlen(c->host)>=sizeof(g_cfg.host) ||
    strlen(c->username)>=sizeof(g_cfg.username) || strlen(c->password)>=sizeof(g_cfg.password)) return -1;
 /* The payload normally creates this directory during setup; create it here too
  * so first-time SOCKS settings persist on clean installations. */
 if (mkdir("/data/discord-ng", 0777) != 0 && errno != EEXIST) return -1;
 FILE*f=fopen(CFG_PATH,"w");if(!f)return -1;
 int rc=fprintf(f,"%d %d %s %u %s %s\n",!!c->enabled,!!c->fallback_direct,c->host,(unsigned)c->port,c->username[0]?c->username:"-",c->password[0]?c->password:"-");
 if (fclose(f) != 0 || rc < 0) return -1;
 g_cfg=*c;g_loaded=1;return 0;
}
static int connect_host(const char*h,uint16_t p){struct addrinfo hints,*r=NULL;char ps[8];snprintf(ps,sizeof(ps),"%u",p);memset(&hints,0,sizeof(hints));hints.ai_family=AF_INET;hints.ai_socktype=SOCK_STREAM;
 if(getaddrinfo(h,ps,&hints,&r)||!r)return -1;int fd=socket(r->ai_family,r->ai_socktype,r->ai_protocol);if(fd>=0&&connect(fd,r->ai_addr,r->ai_addrlen)){close(fd);fd=-1;}freeaddrinfo(r);return fd;}
static int rdall(int fd,void*p,size_t n){size_t d=0;while(d<n){ssize_t x=recv(fd,(char*)p+d,n-d,0);if(x<=0)return -1;d+=(size_t)x;}return 0;}
static int wrall(int fd,const void*p,size_t n){size_t d=0;while(d<n){ssize_t x=send(fd,(const char*)p+d,n-d,0);if(x<=0)return -1;d+=(size_t)x;}return 0;}
static int socks_auth(int fd,const socks5_config_t*c){uint8_t h[4]={5,(uint8_t)(c->username[0]?2:1),0,2};size_t hn=c->username[0]?4:3;if(wrall(fd,h,hn)||rdall(fd,h,2)||h[0]!=5)return -1;
 if(h[1]==0)return 0;if(h[1]!=2||!c->username[0])return -1;
 size_t un=strlen(c->username),pn=strlen(c->password);if(un>255||pn>255)return -1;uint8_t a[2+255+1+255],r[2];size_t n=0;a[n++]=1;a[n++]=(uint8_t)un;memcpy(a+n,c->username,un);n+=un;a[n++]=(uint8_t)pn;memcpy(a+n,c->password,pn);n+=pn;
 if(wrall(fd,a,n)||rdall(fd,r,2)||r[1]!=0)return -1;return 0;}
static int req(int fd,uint8_t cmd,const char*host,uint16_t port,uint8_t*reply,size_t cap,size_t*outn){uint8_t b[300];size_t n=0;b[n++]=5;b[n++]=cmd;b[n++]=0;
 struct in_addr a;if(inet_pton(AF_INET,host,&a)==1){b[n++]=1;memcpy(b+n,&a,4);n+=4;}else{size_t l=strlen(host);if(!l||l>255)return -1;b[n++]=3;b[n++]=(uint8_t)l;memcpy(b+n,host,l);n+=l;}b[n++]=(uint8_t)(port>>8);b[n++]=(uint8_t)port;
 if(wrall(fd,b,n))return -1;uint8_t h[4];if(rdall(fd,h,4)||h[0]!=5||h[1]!=0)return -1;size_t al=h[3]==1?4:h[3]==4?16:0;if(h[3]==3){uint8_t l;if(rdall(fd,&l,1))return -1;al=l;}if(!al||4+al+2>cap)return -1;memcpy(reply,h,4);if(rdall(fd,reply+4,al+2))return -1;*outn=4+al+2;return 0;}
int socks5_tcp_connect(const char*host,uint16_t port){socks5_config_t c;socks5_config_get(&c);if(!c.enabled)return -2;int fd=connect_host(c.host,c.port);if(fd<0)return -1;if(socks_auth(fd,&c)){close(fd);return -1;}uint8_t r[300];size_t n;if(req(fd,1,host,port,r,sizeof(r),&n)){close(fd);return -1;}return fd;}
int socks5_udp_associate(socks5_udp_t*out){if(!out)return -1;memset(out,0,sizeof(*out));out->control_fd=-1;socks5_config_t c;socks5_config_get(&c);if(!c.enabled)return -2;
 int fd=connect_host(c.host,c.port);if(fd<0)return -1;if(socks_auth(fd,&c)){close(fd);return -1;}uint8_t r[300];size_t n;if(req(fd,3,"0.0.0.0",0,r,sizeof(r),&n)){close(fd);return -1;}
 if(r[3]!=1){close(fd);return -1;}memcpy(&out->relay.sin_addr,r+4,4);out->relay.sin_port=htons(((uint16_t)r[8]<<8)|r[9]);out->relay.sin_family=AF_INET;
 if(out->relay.sin_addr.s_addr==INADDR_ANY){struct sockaddr_in local;socklen_t sl=sizeof(local);if(getsockname(fd,(struct sockaddr*)&local,&sl)==0)out->relay.sin_addr=local.sin_addr;}
 out->control_fd=fd;return 0;}
ssize_t socks5_udp_send(socks5_udp_t*s,int fd,const void*buf,size_t len,const char*ip,uint16_t port){if(!s||s->control_fd<0||len>1400)return -1;struct in_addr a;if(inet_pton(AF_INET,ip,&a)!=1)return -1;uint8_t p[1500];p[0]=p[1]=p[2]=0;p[3]=1;memcpy(p+4,&a,4);p[8]=(uint8_t)(port>>8);p[9]=(uint8_t)port;memcpy(p+10,buf,len);return sendto(fd,p,len+10,0,(struct sockaddr*)&s->relay,sizeof(s->relay))==(ssize_t)(len+10)?(ssize_t)len:-1;}
ssize_t socks5_udp_recv(socks5_udp_t*s,int fd,void*buf,size_t cap,int flags){(void)s;uint8_t p[1600];ssize_t n=recv(fd,p,sizeof(p),flags);if(n<10||p[0]||p[1]||p[2]||p[3]!=1){errno=EAGAIN;return -1;}size_t z=(size_t)n-10;if(z>cap)z=cap;memcpy(buf,p+10,z);return (ssize_t)z;}
void socks5_udp_close(socks5_udp_t*s){if(s&&s->control_fd>=0){close(s->control_fd);s->control_fd=-1;}}
