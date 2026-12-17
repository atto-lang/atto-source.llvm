"""Actual verified LLVM constant branch CFG and native execution."""
import hashlib,json,pathlib,subprocess,sys,tempfile
compiler,clang=sys.argv[1:]
def run(*args):
    return subprocess.run(args,capture_output=True,timeout=30)
def need(ok,msg):
    if not ok:raise AssertionError(msg)
with tempfile.TemporaryDirectory() as d:
    root=pathlib.Path(d);src=root/"main.atto";ll=root/"main.ll";exe=root/"guest"
    count=0
    for cond in ("true","false"):
        for a,b in ((0,1),(42,7),(7,42)):
            text=f"fnc main():int{{if {cond} {{return {a};}} else {{return {b};}}}}\n"
            src.write_bytes(text.encode())
            ir=run(compiler,str(src))
            need(ir.returncode==0,ir.stderr)
            receipt=run(compiler,"--index-cfg-v1",str(src),"logical")
            need(receipt.returncode==0,(receipt.stderr,ir.stdout))
            doc=json.loads(receipt.stdout)
            need(doc["source_sha256"]==hashlib.sha256(text.encode()).hexdigest(),doc)
            f=doc["functions"][0];blocks={b["id"]:b for b in f["blocks"]}
            entry=blocks[f["entry"]];values={o["id"]:o for o in entry["ops"]}
            need(entry["term"]["op"]=="branch",entry)
            c=values[entry["term"]["condition"]]
            need(c["op"]=="ConstantBool" and c["boolean"]==(cond=="true"),c)
            for edge,v in ((entry["term"]["yes"],a),(entry["term"]["no"],b)):
                block=blocks[edge["target"]]
                definition=next(o for o in block["ops"] if o["id"]==block["term"]["value"])
                need(definition["op"]=="ConstantI64" and int(definition["integer"])==v,block)
            need(receipt.stdout==run(compiler,"--index-cfg-v1",str(src),"logical").stdout,"nondeterminism")
            ll.write_bytes(ir.stdout)
            for opt in ("-O0","-O2"):
                linked=run(clang,opt,str(ll),"-o",str(exe))
                need(linked.returncode==0,linked.stderr)
                guest=run(str(exe))
                need(guest.returncode==(a if cond=="true" else b) and not guest.stdout and not guest.stderr,guest)
            count+=1
    need(count==6,"inventory")
    print("LLVM_CONSTANT_BRANCH_PASS cases=6 native_calls=12")
