//! Narrow typed guard admission: no general dynamic divide or trap substitution.
use atto_compiler::compile;

#[test]
fn terminal_positive_immutable_parameter() {
    for source in [
        "fnc divide(int n,int d):int{if d <= 0 {return -1;}return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,2);}",
        "fnc divide(int n,int d):int{if d <= 0 {return -1;}return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,0);}",
        "fnc divide(int n,int d):int{if d <= 0 {return -1;}return Integer.div_trunc(n+1,d);}pub fnc main():int{return divide(83,2);}",
    ] {
        assert!(compile(source).is_ok(), "{source}");
    }
}

#[test]
fn unproved_or_non_dominating_divisor_is_still_rejected() {
    for source in [
        "fnc divide(int n,int d):int{return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,2);}",
        "fnc divide(int n,int d):int{if d < 0 {return -1;}return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,0);}",
        "fnc divide(int n,int d):int{if n <= 0 {return -1;}return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,0);}",
        "fnc divide(int n,int d):int{if d <= 0 {const int z = 0;}return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,0);}",
        "fnc divide(int n,int d):int{if d <= 0 {return -1;}const int z = 1;return Integer.div_trunc(n,d);}pub fnc main():int{return divide(84,2);}",
        "fnc divide(int n,int d):int{if d <= 0 {return -1;}return Integer.div_trunc(n,d-1);}pub fnc main():int{return divide(84,1);}",
    ] {
        assert!(compile(source).is_err(), "{source}");
    }
}
