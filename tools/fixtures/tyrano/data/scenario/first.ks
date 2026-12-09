[iscript]
window.fixture.begin();
[endscript]

*choices
[glink x=138 y=101 width=44 height=38 color=black text="1" size=17 name="fixture-choice" target="*signal1"]
[glink x=378 y=101 width=44 height=38 color=black text="2" size=17 name="fixture-choice" target="*signal2"]
[glink x=618 y=101 width=44 height=38 color=black text="3" size=17 name="fixture-choice" target="*signal3"]
[glink x=138 y=281 width=44 height=38 color=black text="4" size=17 name="fixture-choice" target="*signal4"]
[glink x=378 y=281 width=44 height=38 color=black text="5" size=17 name="fixture-choice" target="*signal5"]
[glink x=618 y=281 width=44 height=38 color=black text="6" size=17 name="fixture-choice" target="*signal6"]
[glink x=138 y=461 width=44 height=38 color=black text="7" size=17 name="fixture-choice" target="*signal7"]
[glink x=378 y=461 width=44 height=38 color=black text="8" size=17 name="fixture-choice" target="*signal8"]
[glink x=618 y=461 width=44 height=38 color=black text="9" size=17 name="fixture-choice" target="*signal9"]
[iscript]
window.fixture.ready();
[endscript]
[s]

*signal1
[iscript]
window.fixture.select(1);
[endscript]
[jump target="*choices"]
*signal2
[iscript]
window.fixture.select(2);
[endscript]
[jump target="*choices"]
*signal3
[iscript]
window.fixture.select(3);
[endscript]
[jump target="*choices"]
*signal4
[iscript]
window.fixture.select(4);
[endscript]
[jump target="*choices"]
*signal5
[iscript]
window.fixture.select(5);
[endscript]
[jump target="*choices"]
*signal6
[iscript]
window.fixture.select(6);
[endscript]
[jump target="*choices"]
*signal7
[iscript]
window.fixture.select(7);
[endscript]
[jump target="*choices"]
*signal8
[iscript]
window.fixture.select(8);
[endscript]
[jump target="*choices"]
*signal9
[iscript]
window.fixture.select(9);
[endscript]
[jump target="*choices"]
