static void capacity_and_identity_matrix() {
    unsigned cases=0;
    for (std::uint64_t capacity=1; capacity<=4; ++capacity) {
        for (std::uint64_t extra=1; extra<=4; ++extra) {
            for (int settlement=0; settlement<5; ++settlement) {
                const auto limit=capacity+extra;
                L l("Start","End",capacity,limit,{{"Start","Read","Start",typeid(Opened)},{"Start","Close","End",typeid(Closed)}});
                std::vector<L::H> handles;
                for (std::uint64_t i=0;i<capacity;++i) { auto h=l.open(); check(bool(h)); handles.push_back(h); }
                for (int denied=0;denied<3;++denied) check(!l.open());
                auto victim=handles.back(); handles.pop_back();
                if (settlement==0) check(l.abort(victim));
                else {
                    auto p=l.prepare(victim,"Close"); check(bool(p)&&!l.open());
                    if (settlement>=2) check(l.admit(p)&&!l.open());
                    if (settlement>=3) check(l.commit(p)&&!l.open());
                    if (settlement==4) { auto h=l.reply(p,typeid(Closed)); check(bool(h)&&!l.open()); check(l.complete(h)); }
                    else {
                        const auto expected=settlement==1?L::Cancellation::not_admitted:settlement==2?L::Cancellation::outcome_unknown:L::Cancellation::committed;
                        check(l.cancel_outcome(p)==expected);
                    }
                    check(!l.cancel(p)&&!l.reply(p,typeid(Closed)));
                }
                check(!l.abort(victim));
                // Every rejected full-capacity open must preserve the issuance budget.
                for (std::uint64_t i=0;i<extra;++i) {
                    auto h=l.open(); check(bool(h)&&!l.open()); check(l.abort(h));
                }
                check(!l.open());
                // Other occupied slots survive the victim's settlement and repeated denial.
                for (auto h:handles) {
                    auto p=l.prepare(h,"Close"); check(bool(p)&&l.admit(p)&&l.commit(p));
                    auto terminal=l.reply(p,typeid(Closed)); check(bool(terminal)&&l.complete(terminal));
                }
                check(!l.open()); ++cases;
            }
        }
    }
    check(cases==80);
    std::cout<<"PASS capacity matrix cases="<<cases<<" HOST_ONLY\n";
    cases=0;
    for (std::uint64_t limit=1;limit<=4;++limit) {
        for (std::uint64_t generation=1;generation<=limit;++generation) {
            const std::vector<L::Rule> rules{{"Start","Read","Start",typeid(Opened)}};
            L l("Start","End",1,limit,rules), m("Start","End",1,limit,rules);
            for (std::uint64_t g=1;g<generation;++g) check(l.restart()&&m.restart());
            auto h=l.open(), foreign=m.open(); check(bool(h)&&bool(foreign));
            check(!l.prepare(foreign,"Read")&&!m.prepare(h,"Read"));
            for (std::uint64_t ordinal=1;ordinal<=limit;++ordinal) {
                auto p=l.prepare(h,"Read"), q=m.prepare(foreign,"Read"); check(bool(p)&&bool(q));
                check(!l.admit(q)&&!m.admit(p)); check(l.admit(p)&&m.admit(q));
                check(!l.commit(q)&&!m.commit(p)); check(l.commit(p)&&m.commit(q));
                check(!l.reply(q,typeid(Opened))&&!m.reply(p,typeid(Opened)));
                check(l.cancel_outcome(q)==L::Cancellation::rejected&&m.cancel_outcome(p)==L::Cancellation::rejected);
                check(!l.reply(p,typeid(Closed))&&!m.reply(q,typeid(Closed)));
                h=l.reply(p,typeid(Opened)); foreign=m.reply(q,typeid(Opened)); check(bool(h)&&bool(foreign));
                check(!l.abort(foreign)&&!m.abort(h)); ++cases;
            }
            check(l.abort(h)&&m.abort(foreign));
        }
    }
    check(cases==30);
    std::cout<<"PASS colliding authority matrix cases="<<cases<<" HOST_ONLY\n";
}
