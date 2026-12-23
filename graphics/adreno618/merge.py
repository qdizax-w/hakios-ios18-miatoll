"""Mesa 25.0.7 with Bergamota's patch, joined with our freedreno-darwin.patch and src/darwin-drm."""
import os, re, shutil, subprocess
W=os.path.expanduser('~/hakios/gles'); R=os.path.expanduser('~/hakios/darwin/graphics/arcturus/tools/mesa')
B=os.path.expanduser('~/hakios/ref/bergamota/gpu/eagl/mesa/bergamota-mesa-25.0.7.patch')
os.chdir(W+'/mesa')
subprocess.run('git checkout -q . && git clean -fdq src/gallium/targets/osmesa src/darwin-drm',shell=True,check=True)
subprocess.run(['git','apply',B],check=True)
# ours: whole files whose hunks do not overlap
text=open(R+'/freedreno-darwin.patch').read()+'\n'+open(R+'/darwin-sdk.patch').read()
parts=re.split(r'(?m)^(?=--- a/)',text)
want={'meson.build','src/freedreno/drm/meson.build','src/freedreno/drm/msm/msm_priv.h','src/freedreno/meson.build',
      'src/gallium/drivers/freedreno/a6xx/fd6_draw.cc','src/gallium/drivers/freedreno/freedreno_batch.h','src/util/u_endian.h'}
subprocess.run(['git','checkout','-q','meson.build','src/freedreno/meson.build'],check=True)
got=set()
for p in parts:
    m=re.match(r'--- a/(\S+)',p)
    if m and m[1] in want:
        p=re.sub(r'(?m)^Только в .*\n','',p)
        subprocess.run(['patch','-s','--no-backup-if-mismatch','-p1'],input=p,text=True,check=True); got.add(m[1])
assert got==want,want-got
shutil.copytree(R+'/darwin-drm','src/darwin-drm')
shutil.copy(W+'/darwin_hw_drm.c','src/gallium/targets/osmesa/darwin_hw_drm.c')
def sub(f,o,n):
    s=open(f).read(); assert s.count(o)==1,(f,s.count(o),o); open(f,'w').write(s.replace(o,n))
f='src/freedreno/drm/freedreno_bo.c'
sub(f,'''      extern int bergamota_drm_munmap(void *addr, size_t len);
      bergamota_drm_munmap(bo->map, bo->size);''','''      darwin_drm_unmap(bo->dev->fd, bo->handle, bo->map);''')
sub(f,'''   extern void *bergamota_drm_mmap(int fd, size_t len, uint64_t offset);
   return bergamota_drm_mmap(bo->dev->fd, bo->size, offset);''','''   return darwin_drm_map(bo->dev->fd, bo->handle, bo->size);''')
f='src/gallium/targets/osmesa/meson.build'
sub(f,"osmesa_bergamota_files += 'bergamota_hw.c'","osmesa_bergamota_files += ['bergamota_hw.c', 'darwin_hw_drm.c']")
sub(f,"[driver_freedreno, dep_libdrm]","[driver_freedreno, idep_xmlconfig, dep_libdrm]")
f='meson.build'
sub(f,"link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation'],","link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation', '-framework', 'IOSurface'],")
print(subprocess.run(['git','status','--short'],capture_output=True,text=True).stdout)
