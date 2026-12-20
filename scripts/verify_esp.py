from pathlib import Path
import tomllib, hashlib, runpy, subprocess, json,sys
sys.path.insert(0,str(Path.cwd()))
import patch_adt_wave73 as adt
tools=runpy.run_path(str(adt.unified.ADT_TOOLS))
def payload(img,name):
 return subprocess.check_output(['mtype','-i',str(img),'::/EFI/UniXNU/'+name])
def check(img):
 assert img.stat().st_size==134217728
 cfg=tomllib.loads(payload(img,'unixnu.toml').decode('ascii'))
 args,=[x['args'] for x in cfg['entry'] if x['id']==cfg['boot']['default']]
 print(img,'args',len(args.encode('ascii')))
 assert 0<len(args)<=1023 and 'xy-return-sec=780' in args
 data=payload(img,'Payloads/kernel.macho.adt')
 node,end=tools['parse_node'](data,0)
 assert end==len(data)
 def child(n,k):
  return next((x for x in n.children if tools['prop_dict'](x).get('name')==k.encode()+b'\0'),None)
 assert 'product-id' not in tools['prop_dict'](child(node,'product'))
 disp=child(child(node,'arm-io'),'disp0')
 assert disp is None or 'supports-apt' not in tools['prop_dict'](disp)
 print('ADT',hashlib.sha256(data).hexdigest())
 return args,data
base=check(Path('phase3-anim-boot292/esp.img'))
if len(sys.argv)>1:
 p=Path(sys.argv[1])
 assert check(p)==base
 print('PASS ESP',hashlib.sha256(p.read_bytes()).hexdigest())
