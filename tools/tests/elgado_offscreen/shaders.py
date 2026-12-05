import re, struct, subprocess as sp
from pathlib import Path

def variant(src,lab,tool):
    text=sp.check_output([tool("spirv-dis"),'--raw-id',src],text=True)
    def rid(pattern):
        return re.search(pattern,text,re.MULTILINE)[1]
    u=rid(r'^\s*(%\d+) = OpTypeInt 32 0$')
    v=rid(r'^\s*(%\d+) = OpTypeVector '+u+' 4$')
    si=rid(r'^\s*(%\d+) = OpTypeInt 32 1$'); spi=rid(r'^\s*(%\d+) = OpTypePointer Input '+si+'$')
    zero=rid(r'^\s*(%\d+) = OpConstant '+u+' 0$')
    ssbo=rid(r'OpName (%\d+) "ssbo0"')
    bptr=rid(r'^\s*'+ssbo+r' = OpVariable (%\d+) StorageBuffer')
    ptru=rid(r'^\s*(%\d+) = OpTypePointer StorageBuffer '+u+'$')
    bank={rid(r'OpName (%\d+) "c'+str(b)+'"'):b-3 for b in (3,4,5,6)}
    out=[];entry=False;changed={k:0 for k in bank}
    for line in text.splitlines():
        t=line.strip()
        if t.startswith('OpCapability ') and not any('OpCapability DrawParameters' in x for x in out):out.append('OpCapability DrawParameters')
        if t.startswith('OpEntryPoint Vertex '):line+=' %draw'
        if t.startswith('OpDecorate ') and not any('OpDecorate %draw ' in x for x in out):
            out+=['OpDecorate %draw BuiltIn DrawIndex','OpDecorate %raw_array ArrayStride 16','OpDecorate %raw_struct Block','OpMemberDecorate %raw_struct 0 Offset 0']
            for i,name in enumerate(('%owners','%rows','%raw')):
                out+=[f'OpDecorate {name} DescriptorSet 3',f'OpDecorate {name} Binding {i}',f'OpDecorate {name} NonWritable']
        if ' = OpFunction ' in line and not entry:
            entry=True
            out+=['%raw_array = OpTypeRuntimeArray '+v,'%raw_struct = OpTypeStruct %raw_array','%ptr_struct = OpTypePointer StorageBuffer %raw_struct','%ptr_vec = OpTypePointer StorageBuffer '+v,
                  f'%draw = OpVariable {spi} Input',f'%owners = OpVariable {bptr} StorageBuffer','%rows = OpVariable %ptr_struct StorageBuffer','%raw = OpVariable %ptr_struct StorageBuffer']
        match=re.match(r'\s*(%\d+) = (Op(?:InBounds)?AccessChain) %\d+ (%\d+) (%\d+) (%\d+)\s*$',line)
        if match and match[3] in bank:
            key,opcode,var,member,column=match.groups();assert member==zero
            lane=bank[var];changed[var]+=1
            out+=[f'%idx{key[1:]} = OpIAdd {u} %base{lane} {column}',f'{key} = {opcode} %ptr_vec %raw {zero} %idx{key[1:]}'];continue
        out.append(line)
        if t.endswith(' = OpLabel') and not any('= OpLoad '+si+' %draw' in x for x in out):
            out += [f'%id = OpLoad {si} %draw',f'%pi = OpAccessChain {ptru} %owners {zero} %id',f'%owner = OpLoad {u} %pi',f'%pr = OpAccessChain %ptr_vec %rows {zero} %owner',f'%row = OpLoad {v} %pr']
            out += [f'%base{i} = OpCompositeExtract {u} %row {i}' for i in range(4)]
    assert all(changed.values())
    txt=lab/(src.stem+'-table.s');dst=txt.with_suffix('.spv');txt.write_text('\n'.join(out)+'\n')
    sp.run([tool("spirv-as"),'--target-env','vulkan1.1',txt,'-o',dst],check=True)
    sp.run([tool("spirv-val"),'--target-env','vulkan1.1',dst],check=True)
    return dst
def fnv(data):
    v=14695981039346656037
    for w, in struct.iter_unpack('<I',data):v=((v^w)*1099511628211)&0xffffffffffffffff
    return v
def gen(files,lab,tool):
    listing=[]
    for i,p in enumerate(files):
        path=Path(p);dst=variant(path,lab,tool)
        code=dst.read_bytes();listing.append('static constexpr uint32_t vert'+str(i)+'[]={'+','.join(str(w)+'u' for w, in struct.iter_unpack('<I',code))+'};')
        listing.append(f'static constexpr uint64_t hash{i}=0x{fnv(path.read_bytes()):016x}ull;')
    listing.append('static constexpr Binary variants[]={'+','.join('{hash%d,vert%d,sizeof(vert%d)}'%(i,i,i) for i in range(len(files)))+'};')
    (lab/'variants.inc').write_text('\n'.join(listing))
source_hash = 0x6111857B8F89DBE6
bank_lengths = (4, 1, 1, 1)
bank_bases = (0, 4, 5, 6)


def once(s, old, new):
    if s.count(old) != 1:
        raise ValueError("expected one occurrence of " + old[:100])
    return s.replace(old, new)


def generate_shader(src,lab,tool):
    original = src.read_bytes()
    if fnv(original) != source_hash:
        raise ValueError(f"uncertified source SPIR-V {fnv(original):016x}")
    text = sp.check_output([tool("spirv-dis"), "--raw-id", src], text=True)
    def ident(pattern):
        return re.search(pattern, text, re.MULTILINE)[1]
    u = ident(r"^\s*(%\d+) = OpTypeInt 32 0$")
    signed = ident(r"^\s*(%\d+) = OpTypeInt 32 1$")
    draw_ptr = ident(r"^\s*(%\d+) = OpTypePointer Input "+signed+r"$")
    zero = ident(r"^\s*(%\d+) = OpConstant "+u+r" 0$")
    ssbo = ident(r'OpName (%\d+) "ssbo0"')
    owner_ptr = ident(r"^\s*"+ssbo+r" = OpVariable (%\d+) StorageBuffer")
    ptr_u = ident(r"^\s*(%\d+) = OpTypePointer StorageBuffer "+u+r"$")
    banks = {ident(r'OpName (%\d+) "c'+str(n)+'"'):n-3 for n in range(3,7)}
    uniform = ident(r"^\s*"+next(iter(banks))+r" = OpVariable (%\d+) Uniform")
    st = ident(r"^\s*"+uniform+r" = OpTypePointer Uniform (%\d+)$")
    arr = ident(r"^\s*"+st+r" = OpTypeStruct (%\d+)$")
    length = ident(r"^\s*"+arr+r" = OpTypeArray %\d+ (%\d+)$")
    assert f"OpDecorate {arr} ArrayStride 16" in text and f"OpDecorate {st} Block" in text
    constants = {k:int(v) for k,v in re.findall(r"^\s*(%\d+) = OpConstant "+u+r" (\d+)$", text, re.M)}
    assert constants[length]==4096
    cols = list(range(8))
    labels = {n:next((k for k,v in constants.items() if v==n),f"%packed_literal_{n}") for n in cols}
    new_constants = [f"{labels[n]} = OpConstant {u} {n}" for n in cols if labels[n] not in constants]
    access = re.compile(r"\s*(%\d+) = (Op(?:InBounds)?AccessChain) (%\d+) (%\d+) (%\d+) (%\d+)\s*$")
    entry = ident(r'OpEntryPoint Vertex (%\d+) "[^"]+"')
    result = []
    decorated = declared = initialized = False
    current = None
    rewrites = [0,0,0,0]
    for line in text.splitlines():
        t=line.strip()
        if t.startswith("OpCapability ") and not result.count("OpCapability DrawParameters"):
            result.append("OpCapability DrawParameters")
        if t.startswith("OpEntryPoint Vertex "):
            line += " %packed_draw"
        if t.startswith("OpDecorate ") and not decorated:
            result.extend(["OpDecorate %packed_draw BuiltIn DrawIndex",
                           "OpDecorate %packed_owner DescriptorSet 3","OpDecorate %packed_owner Binding 0",
                           "OpDecorate %packed_owner NonWritable","OpDecorate %packed_data DescriptorSet 3",
                           "OpDecorate %packed_data Binding 1"])
            decorated=True
        if " = OpFunction " in line:
            current=t.split()[0]
            if not declared:
                result.extend([*new_constants,f"%packed_draw = OpVariable {draw_ptr} Input",
                               f"%packed_owner = OpVariable {owner_ptr} StorageBuffer",
                               f"%packed_data = OpVariable {uniform} Uniform"])
                declared=True
        m=access.fullmatch(line)
        if m and m[4] in banks:
            name,op,ptr,bank,member,column=m.groups()
            lane=banks[bank]
            assert current==entry and member==zero and 0<=constants[column]<bank_lengths[lane]
            col=bank_bases[lane]+constants[column]
            result.append(f"{name} = {op} {ptr} %packed_data {zero} %packed_idx_{col}")
            rewrites[lane]+=1
            continue
        if current and any(re.search(r"(?<!\w)"+k+r"(?!\d)", t) for k in banks):
            raise ValueError("unrewritten use of original bank: "+t)
        result.append(line)
        if current==entry and t.endswith(" = OpLabel") and not initialized:
            result.extend([f"%packed_id = OpLoad {signed} %packed_draw",
                           f"%packed_ptr = OpAccessChain {ptr_u} %packed_owner {zero} %packed_id",
                           f"%packed_row = OpLoad {u} %packed_ptr",
                           f"%packed_idx_0 = OpIMul {u} %packed_row {labels[7]}"])
            result.extend(f"%packed_idx_{i} = OpIAdd {u} %packed_idx_0 {labels[i]}" for i in range(1,7))
            initialized=True
    assert initialized and rewrites==[16,1,1,3], rewrites
    assembly=lab/"packed-hot.s";out=lab/"packed-hot.spv"
    assembly.write_text("\n".join(result)+"\n",encoding="utf8")
    sp.run([tool("spirv-as"),"--target-env","vulkan1.1",assembly,"-o",out],check=True)
    sp.run([tool("spirv-val"),"--target-env","vulkan1.1",out],check=True)
    binary=out.read_bytes()
    words=",".join(str(w)+"u" for w, in struct.iter_unpack("<I",binary))
    (lab/"packed.inc").write_text("static constexpr uint32_t packed_code[]={"+words+"};\n"+
        f"static constexpr Binary variants[]={{{{0x{source_hash:016x}ull,packed_code,sizeof(packed_code)}}}};\n",
        encoding="ascii")
    print(f"original={source_hash:016x} packed={fnv(binary):016x} bytes={len(binary)} rewritten={rewrites}")
