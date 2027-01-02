#!/usr/bin/env python3
"""Native typed array record adoption across caller/callee ownership regions."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

NODE = """define class Node as
  pub let int key = 7;
  pub val Array<int> child = new Array<int>();
end
"""
TREE = """define class Tree as
  pub val Array<Node> nodes = new Array<Node>();
  pub append(mut self)():void {
    self.nodes.add(new Node());
    return;
  }
end
"""
EXPLICIT = NODE.replace("child = new Array<int>();", "child;")
MUTABLE_NODE = NODE.replace("end", """pub change(mut self)(int value):void {
        set self.key <- value; self.child.add(value+2); return;
    }
    pub read():int {return self.key+self.child.get(0);}
end""")
TARGET = """define class Target as pub val int id; end
define class Registry as
  pub val Array<Target> targets = new Array<Target>();
  pub append(mut self)(rebind Target target):void {
    self.targets.add(take! target); return;
  }
end
"""
POSITIVE = {
    "borrowed-array-formals": """fnc sum(Array<int> values):int {
        let int result=0;
        for (const v of values) {set result <- result+v;}
        return result;
    }
    fnc append(mut Array<int> values):void {
      values.add(22); return;
    }
    pub fnc main():int {
      val Array<int> values=new Array<int>();
      values.add(20); append(borrow! values); return sum(values);
    }""",
    "borrowed-array-literal": """define class Segment as pub val int id; end
    fnc segment(int id):Segment {return new Segment(id);}
    fnc sum(Array<Segment> values):int {
      let int result=0;
      for (const v of values) {set result <- result+v.id;}
      return result;
    }
    pub fnc main():int {return sum(Array.of(segment(20),segment(22)));}""",
    "nested-factory-temporary-loan": """define class Inner as
      pub val Array<int> values;
      pub read():int {return self.values.get(0);}
    end
    define class Outer as pub val Inner inner;end
    fnc make_inner():Inner {
      val Array<int> values=new Array<int>();
      values.add(42);return new Inner(take! values);
    }
    fnc make_outer():Outer {return new Outer(make_inner());}
    fnc read(Outer owner):int {return owner.inner.read();}
    pub fnc main():int {return read(make_outer());}""",
    "returned-default-array-and-iteration-loan": MUTABLE_NODE + TREE + """
    fnc make():Tree {return new Tree();}
    pub fnc main():int {
      val Tree tree=make();
      tree.append();
      tree.nodes[0].change(20);
      let int result=0;
      for (const node of tree.nodes) {set result <- node.read();}
      return result;
    }""",
    "owning-element-factory-and-named-transfer": """define class Inner as
      pub val Array<int> values;
      pub read():int {return self.values.get(0);}
    end
    define class Outer as
      pub val Inner inner;
      pub read():int {return self.inner.read();}
    end
    fnc inner(int value):Inner {
      val Array<int> values=new Array<int>(); values.add(value);
      return new Inner(take! values);
    }
    fnc outer(int value):Outer {return new Outer(inner(value));}
    pub fnc main():int {
      val Array<Outer> values=new Array<Outer>();
      val Outer first=outer(20);
      values.add(take! first);
      values.add(outer(22));
      let int result=0;
      for (const item of values) {set result <- result+item.read();}
      return result;
    }""",
    "owning-read-loan": NODE + """pub fnc main():int {
        val Array<Node> values=new Array<Node>();
        values.add(new Node()); val Node alias=values.get(0);
        return alias.key + 35;
    }""",
    "root-lexical-element-loan": MUTABLE_NODE + TREE + """
    fnc update(mut Tree tree):void {
      val current=borrow! mut tree.nodes[0];
      current.change(20); return;
    }
    pub fnc main():int {
      val Tree tree=new Tree(); tree.append(); update(borrow! tree);
      val node=tree.nodes.get(0);
      return node.read();
    }""",
    "ordered-owner-zero-before-factory-call": MUTABLE_NODE + TREE + """
    fnc make():Tree {return new Tree();}
    pub fnc main():int {
      val Tree first=make(); first.append();
      val second=make(); second.append();
      second.nodes[0].change(20);
      return second.nodes[0].read();
    }""",
    "structured-owning-result": """define class Owner as
        pub val Array<int> values;
    end
    fnc make(bool left):Owner {
      if left do
        val Array<int> values=new Array<int>();
        values.add(42);
        return new Owner(take! values);
      fi
      val Array<int> values=new Array<int>();
      values.add(19);
      return new Owner(take! values);
    }
    pub fnc main():int {
      val Owner a=make(true);
      val Owner b=make(false);
      return a.values.get(0)+(b.values.get(0)-19);
    }""",
    "consumed-nominal-formal": TARGET + """pub fnc main():int {
        val Registry registry = new Registry();
        val Target target = new Target(20);
        registry.append(take! target);
        registry.append(new Target(22));
        return registry.targets[0].id + registry.targets[1].id;
    }""",
    "cross-region": NODE + TREE + """pub fnc main():int {
        val Tree tree=new Tree();
        tree.nodes.add(new Node());
        tree.append();
        return tree.nodes.size + 40;
    }""",
    "explicit-transfer": EXPLICIT + TREE.replace("self.nodes.add(new Node());",
        "val Array<int> child = new Array<int>(); child.add(42); self.nodes.add(new Node(take! child));") +
        """pub fnc main():int {
        val Tree tree=new Tree();
        tree.nodes.add(new Node(new Array<int>()));
        tree.append();
        return tree.nodes.size + 40;
    }""",
    "indexed-mutable-method-and-field": MUTABLE_NODE + TREE + """pub fnc main():int {
        val Tree tree=new Tree();
        tree.nodes.add(new Node()); tree.append();
        tree.nodes[1].change(20);
        if tree.nodes[1].key eq 20 do return tree.nodes[1].read(); fi
        return 1;
    }""",
    "scoped-index-loan": MUTABLE_NODE + TREE + """pub fnc main():int {
        val Tree tree=new Tree();
        tree.nodes.add(new Node()); tree.append();
        if tree.nodes.size eq 2 do
          val current=borrow! mut tree.nodes[1];
          current.change(20);
          set current.key <- 20;
        fi
        return tree.nodes[1].read();
    }""",
    "scoped-loan-early-return": MUTABLE_NODE + TREE + """
        fnc mutate(mut Tree tree):int {
          if tree.nodes.size eq 1 do
            val current=borrow! mut tree.nodes[0];
            current.change(20);
            return 1;
          fi
          return 0;
        }
        pub fnc main():int {
          val Tree tree=new Tree(); tree.append();
          val int result=mutate(borrow! tree);
          if result eq 1 do return tree.nodes[0].read(); fi
          return 0;
        }""",
    "flat-mutable-element": """define class Key as pub let int value=0; end
        pub fnc main():int {
          val Array<Key> values=new Array<Key>();
          values.add(new Key()); values.add(new Key());
          return values.size + 40;
        }""",
}
NEGATIVE = {
    "readonly-array-formal-write": """fnc bad(Array<int> values):void {
        values.add(1); return;
    }
    pub fnc main():int {return 42;}""",
    "conflicting-array-formals": """fnc bad(mut Array<int> first, Array<int> second):int {
      return second.size;
    }
    pub fnc main():int {
      val Array<int> values=new Array<int>();
      return bad(borrow! values,values);
    }""",
    "array-formal-wrong-type": """fnc bad(Array<int> values):int {return 42;}
    pub fnc main():int {return bad(Array.of("wrong"));}""",
    "root-read-loan-growth-conflict": MUTABLE_NODE + TREE + """
    pub fnc main():int {
      val Tree tree=new Tree(); tree.append();
      val node=tree.nodes.get(0);
      tree.append(); return 42;
    }""",
    "implicit-nominal-owner": TARGET + """pub fnc main():int {
        val Registry registry=new Registry(); val Target target=new Target(42);
        registry.append(target); return 42;
    }""",
    "moved-nominal-owner": TARGET + """pub fnc main():int {
        val Registry registry=new Registry(); val Target target=new Target(42);
        registry.append(take! target); return target.id;
    }""",
    "duplicate-nominal-transfer": TARGET + """pub fnc main():int {
        val Registry registry=new Registry(); val Target target=new Target(42);
        registry.append(take! target); registry.append(take! target); return 42;
    }""",
    "implicit-child-alias": EXPLICIT + """pub fnc main():int {
        val Array<Node> values=new Array<Node>();
        val Array<int> child=new Array<int>();
        values.add(new Node(child)); return 42;
    }""",
    "child-after-transfer": EXPLICIT + """pub fnc main():int {
        val Array<Node> values=new Array<Node>();
        val Array<int> child=new Array<int>();
        values.add(new Node(take! child)); child.add(42); return 42;
    }""",
    "wrong-element-type": NODE + """pub fnc main():int {
        val Array<int> values=new Array<int>();
        values.add(new Node()); return 42;
    }""",
    "owning-read-loan-write": NODE + """pub fnc main():int {
        val Array<Node> values=new Array<Node>();
        values.add(new Node()); val Node alias=values.get(0);
        alias.child.add(42); return 42;
    }""",
    "conflicting-argument-read": MUTABLE_NODE + TREE + """pub fnc main():int {
        val Tree tree=new Tree(); tree.append();
        tree.nodes[0].change(tree.nodes[0].key); return 42;
    }""",
    "scoped-loan-growth-conflict": MUTABLE_NODE + TREE + """pub fnc main():int {
        val Tree tree=new Tree(); tree.append();
        if tree.nodes.size eq 1 do
          val current=borrow! mut tree.nodes[0];
          tree.append();
          current.change(20);
        fi
        return 42;
    }""",
    "scoped-readonly-loan-write": MUTABLE_NODE + TREE + """pub fnc main():int {
        val Tree tree=new Tree(); tree.append();
        if tree.nodes.size eq 1 do
          val current=borrow! tree.nodes[0];
          current.change(20);
        fi
        return 42;
    }""",
    "private-element-field": NODE.replace("pub let int key", "let int key") + TREE + """
        pub fnc main():int {val Tree tree=new Tree(); tree.append(); return tree.nodes[0].key;}
    """,
    "self-adoption": """define class Node as pub val Array<Node> children; end
        pub fnc main():int {
          val Array<Node> values=new Array<Node>();
          values.add(new Node(take! values)); return 42;
        }""",
}

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--compiler",required=True)
    parser.add_argument("--clang",required=True)
    parser.add_argument("--sanitize",action="store_true")
    args=parser.parse_args()
    root=Path(__file__).resolve().parents[1]
    runtime=root/"src/main/cpp/oreslang/runtime"
    flags=["-fsanitize=address,undefined","-fno-omit-frame-pointer"] if args.sanitize else []
    env=os.environ.copy()
    if args.sanitize:
        env["ASAN_OPTIONS"]="detect_leaks="+("1" if os.uname().sysname=="Linux" else "0")
        env["UBSAN_OPTIONS"]="halt_on_error=1"
    with tempfile.TemporaryDirectory(prefix="ores-owned-array-elements-") as directory:
        work=Path(directory)
        for name,source in {**POSITIVE,**NEGATIVE}.items():
            path=work/(name+".atto")
            path.write_text(source)
            compiled=subprocess.run([args.compiler,str(path)],capture_output=True,text=True,timeout=45)
            if name in NEGATIVE:
                assert compiled.returncode and not compiled.stdout.strip(),(name,compiled)
                print("PASS rejection",name)
                continue
            assert compiled.returncode==0 and compiled.stdout.strip(),(name,compiled.stderr)
            ir=work/(name+".ll")
            ir.write_text(compiled.stdout)
            for opt in ("-O0","-O2"):
                executable=work/(name+opt)
                subprocess.run([args.clang,opt,*flags,"-I",str(root/"src/main/cpp"),
                    str(ir),str(runtime/"NativeIntArrayRegion.c"),str(runtime/"NativeRecordRegion.c"),
                    "-o",str(executable)],check=True,timeout=45)
                executed=subprocess.run([str(executable)],env=env,capture_output=True,timeout=15)
                assert executed.returncode==42 and not executed.stdout and not executed.stderr,(name,opt,executed)
            print("PASS native",name)
if __name__=="__main__":
    main()
