/* SPDX-License-Identifier: GPL-2.0-or-later */
/* R300 path, GLSL 1.10. All resources die with the single-shot context. */
API(void,glGenFramebuffersEXT,int,U *);
API(void,glBindFramebufferEXT,U,U);
API(void,glFramebufferTexture2DEXT,U,U,U,U,int);
API(void,glGenRenderbuffersEXT,int,U *);
API(void,glBindRenderbufferEXT,U,U);
API(void,glRenderbufferStorageEXT,U,U,int,int);
API(void,glFramebufferRenderbufferEXT,U,U,U,U);
API(U,glCheckFramebufferStatusEXT,U);
API(Obj,glCreateShaderObjectARB,U);
API(void,glShaderSourceARB,Obj,int,const char **,const int *);
API(void,glCompileShaderARB,Obj);
API(Obj,glCreateProgramObjectARB,void);
API(void,glAttachObjectARB,Obj,Obj);
API(void,glLinkProgramARB,Obj);
API(void,glGetObjectParameterivARB,Obj,U,int *);
API(void,glGetInfoLogARB,Obj,int,int *,char *);
API(void,glUseProgramObjectARB,Obj);
API(int,glGetUniformLocationARB,Obj,const char *);
API(void,glUniform1iARB,int,int);
API(void,glUniform2fARB,int,float,float);
static U fb[3],surface[5];
static Obj programs[3];
static int bind_ultra(ConnectionID lib) {
    int missing=0;
    LOAD(glGenFramebuffersEXT); LOAD(glBindFramebufferEXT); LOAD(glFramebufferTexture2DEXT);
    LOAD(glGenRenderbuffersEXT); LOAD(glBindRenderbufferEXT); LOAD(glRenderbufferStorageEXT);
    LOAD(glFramebufferRenderbufferEXT); LOAD(glCheckFramebufferStatusEXT);
    LOAD(glCreateShaderObjectARB); LOAD(glShaderSourceARB); LOAD(glCompileShaderARB);
    LOAD(glCreateProgramObjectARB); LOAD(glAttachObjectARB); LOAD(glLinkProgramARB);
    LOAD(glGetObjectParameterivARB); LOAD(glGetInfoLogARB); LOAD(glUseProgramObjectARB);
    LOAD(glGetUniformLocationARB); LOAD(glUniform1iARB); LOAD(glUniform2fARB);
    return !missing && glActiveTexture && glTexCoordPointer && glBindTexture && glGenTextures;
}
static const char *vertex_stage=
    "#version 110\nvarying vec2 p; void main(){gl_Position=gl_Vertex;p=gl_MultiTexCoord0.xy;}";
static const char *common=
    "#version 110\nvarying vec2 p;uniform sampler2D base,aux;uniform vec2 timeLine;"
    "vec2 at(vec2 t){return clamp(t,vec2(0.5),vec2(639.5,399.5))/vec2(1024.,512.);}";
static const char *effects[3]={
    "void main(){vec4 a=texture2D(base,at(p));"
    "vec2 w=texture2D(aux,(p+timeLine.x)/64.).rg*255.-vec2(8.,3.);"
    "vec3 r=texture2D(base,at(vec2(p.x,2.*timeLine.y-p.y)+w)).rgb;"
    "gl_FragColor=vec4(mix(a.rgb,r,.39*(1.-step(.5,a.a))),1.);}",
    "vec3 tap(float d){return max(texture2D(base,at(p+vec2(d,0.))).rgb-vec3(.6),vec3(0.));}"
    "void main(){gl_FragColor=vec4((tap(-4.)+4.*tap(-2.)+6.*tap(0.)+4.*tap(2.)+tap(4.))/16.,1.);}",
    "vec3 tap(float d){return texture2D(aux,at(p+vec2(0.,d))).rgb;}"
    "void main(){vec2 q=p/vec2(640.,400.)-.5;"
    "vec3 glow=tap(-4.)+4.*tap(-2.)+6.*tap(0.)+4.*tap(2.)+tap(4.);"
    "gl_FragColor=vec4((texture2D(base,at(p)).rgb+.075*glow)*(1.-.56*dot(q,q)),1.);}"
};
static int built(Obj o,U key,int stage) {
    int ok=0,n=0;char log[420]={0};
    glGetObjectParameterivARB(o,key,&ok);
    glGetInfoLogARB(o,sizeof log-1,&n,log);
    note("shader stage=%d query=%x ok=%d log=%.410s",stage,key,ok,log);
    return ok;
}
static void source_texture(U t,U id) {
    glActiveTexture(t);glBindTexture(TEX,id);
}
static int init_ultra(void) {
    int size=0,units=0;
    glGetIntegerv(0xd33,&size); glGetIntegerv(0x8872,&units);
    const char *lang=glGetString(0x8b8c);
    note("ultra glsl=%.100s max_tex=%d samplers=%d",lang?lang:"?",size,units);
    if (size<2048 || units<2 || !lang) return 0;
    glGenTextures(5,surface);glGenFramebuffersEXT(3,fb);
    for (int i=0;i<4;i++) {
        U filter=i==0?0x2601:0x2600;
        source_texture(UNIT0,surface[i]);
        glTexParameteri(TEX,0x2800,filter);glTexParameteri(TEX,0x2801,filter);
        if (i==3) {glTexImage2D(TEX,0,0x8051,TILE,TILE,0,0x1907,BYTE,waves);break;}
        int w=i?1024:2048;
        glTexImage2D(TEX,0,0x8058,w,w/2,0,RGBA8,BYTE,NULL);
        glBindFramebufferEXT(0x8d40,fb[i]);
        glFramebufferTexture2DEXT(0x8d40,0x8ce0,TEX,surface[i],0);
        if (!i) {
            U rb=0;
            glGenRenderbuffersEXT(1,&rb);glBindRenderbufferEXT(0x8d41,rb);
            glRenderbufferStorageEXT(0x8d41,0x81a6,w,w/2);
            glFramebufferRenderbufferEXT(0x8d40,0x8d00,0x8d41,rb);
        }
        U status=glCheckFramebufferStatusEXT(0x8d40);
        note("fbo pass=%d width=%d status=%x",i,w,status);
        if (status!=0x8cd5) return 0;
    }
    glBindFramebufferEXT(0x8d40,0);
    Obj vs=glCreateShaderObjectARB(0x8b31);
    if (!vs) return 0;
    glShaderSourceARB(vs,1,&vertex_stage,NULL);glCompileShaderARB(vs);
    if (!built(vs,0x8b81,-1)) return 0;
    for (int i=0;i<3;i++) {
        Obj fs=glCreateShaderObjectARB(0x8b30),p=glCreateProgramObjectARB();
        if (!fs || !p) return 0;
        const char *src[]={common,effects[i]};
        glShaderSourceARB(fs,2,src,NULL);glCompileShaderARB(fs);
        if (!built(fs,0x8b81,i)) return 0;
        glAttachObjectARB(p,vs);glAttachObjectARB(p,fs);glLinkProgramARB(p);
        if (!built(p,0x8b82,i)) return 0;
        programs[i]=p;
        glUseProgramObjectARB(p);
        glUniform1iARB(glGetUniformLocationARB(p,"base"),0);
        glUniform1iARB(glGetUniformLocationARB(p,"aux"),1);
    }
    glUseProgramObjectARB(NULL);
    source_texture(UNIT0,surface[4]);
    return 1;
}
static void resolve(void) {
    glDisable(0xb71);glDisable(BLEND);
    glViewport(0,0,PW,PH);
    for (int i=0;i<3;i++) {
        glBindFramebufferEXT(0x8d40,i==2?0:fb[i+1]);
        glUseProgramObjectARB(programs[i]);
        if (!i) glUniform2fARB(glGetUniformLocationARB(programs[i],"timeLine"),sceneFrame,waterline);
        source_texture(UNIT1,surface[i==2?2:3]);
        source_texture(UNIT0,surface[i?1:0]);
        glBegin(7);
        glTexCoord2f(0,0);glVertex3f(-1,-1,0);
        glTexCoord2f(PW,0);glVertex3f(1,-1,0);
        glTexCoord2f(PW,PH);glVertex3f(1,1,0);
        glTexCoord2f(0,PH);glVertex3f(-1,1,0);
        glEnd();
    }
    glUseProgramObjectARB(NULL);
    source_texture(UNIT1,0);source_texture(UNIT0,surface[4]);
}
