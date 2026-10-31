// C++ probe: a type that is not trivially copyable is passed by invisible reference (pointer in a GPR)
// even when it is small; ABI_BRIDGE.md §3.1.
struct NonTrivial {
    long a;
    NonTrivial(const NonTrivial&);
    ~NonTrivial();
};
long non_trivial_by_reference(NonTrivial x) { return x.a; }
