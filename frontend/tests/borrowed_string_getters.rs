use atto_compiler::compile;

fn guest(body: &str) -> String {
    format!(r#"define class Profile as
        pub val String name = "Ada";
        pub val int age = 42;
        pub years(): int {{ return self.age; }}
        pub label(): String {{ {body} }}
    end
    pub fnc main(): int {{
        val p = new Profile();
        if p.label() == "Ada"; then return p.years(); fi
        return 0;
    }}"#)
}

#[test]
fn owned_results_require_an_explicit_snapshot() {
    for body in ["return self.name;", "val s = self.name; return s;",
                 "val String s = self.name; return s;"] {
        let err = compile(&guest(body)).unwrap_err();
        assert_eq!(err.code, "E_MOVE_FROM_BORROWED_FIELD", "{body}: {err}");
    }
}

#[test]
fn scalar_reads_and_copied_text_survive_frontend_checking() {
    for body in ["return copy! self.name;", "return copy!! self.name;",
                 "if self.name == \"Ada\"; then return copy! self.name; fi return \"\";"] {
        compile(&guest(body)).unwrap_or_else(|err| panic!("{body}: {err}"));
    }
}
