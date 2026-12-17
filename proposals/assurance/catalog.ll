; Standalone AOT reference for the synthetic immutable revision 3.
define internal i64 @admit(i64 %year, i64 %revision, i64 %id) {
  %fresh = icmp eq i64 %revision, 3
  %x = icmp eq i64 %id, 7
  %y = icmp eq i64 %id, 9
  %z = icmp eq i64 %id, 8
  %first = or i1 %x, %y
  %old = icmp eq i64 %year, 2014
  %new = icmp eq i64 %year, 2015
  %one = and i1 %first, %old
  %two = and i1 %z, %new
  %match = or i1 %one, %two
  %allowed = and i1 %fresh, %match
  %result = select i1 %allowed, i64 %id, i64 0
  ret i64 %result
}
define i64 @choose(i64 %year, i64 %rev, i64 %a, i64 %sa, i64 %b, i64 %sb) {
  %l = call i64 @admit(i64 %year, i64 %rev, i64 %a)
  %r = call i64 @admit(i64 %year, i64 %rev, i64 %b)
  %skip = icmp eq i64 %l, 0
  %eligible = icmp ne i64 %r, 0
  %wins = icmp sgt i64 %sb, %sa
  %better = and i1 %eligible, %wins
  %useR = or i1 %skip, %better
  %result = select i1 %useR, i64 %r, i64 %l
  ret i64 %result
}
