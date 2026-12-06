#!/usr/bin/env python3
"""Write the RTF samples of test/corpus.

  report.rtf     LibreOffice's conversion of report.docx (soffice on PATH)
  rtf_word.rtf   hand-written in the style Word writes: a stylesheet with
                 headings, list tables (bullets, numbers, nesting), old
                 \\pn numbering, a table with horizontal and vertical
                 merges, fields, a picture, footnote and header text that
                 must not appear, \\u escapes with \\uc fallbacks, symbols
  rtf_cjk.rtf    \\ansicpg932 with a Shift_JIS font: double-byte \\'hh
                 pairs, a cp1251 font run, and \\u text

usage: python3 test/tools/gen_rtf.py test/corpus
"""
import os
import shutil
import subprocess
import sys
import tempfile

WORD = r"""{\rtf1\ansi\ansicpg1252\deff0\nouicompat\deflang1033{\fonttbl{\f0\fnil\fcharset0 Calibri;}{\f1\fnil\fcharset2 Symbol;}{\f2\fmodern\fcharset0 Courier New;}}
{\colortbl ;\red0\green0\blue255;}
{\*\generator Riched20 10.0.19041}{\info{\title Ignored title}{\author Someone}}
{\stylesheet{\s0\snext0 Normal;}{\s1\sbasedon0\snext0\outlinelevel0 heading 1;}{\s2\sbasedon0\snext0\outlinelevel1 heading 2;}{\s15\sbasedon0 Title;}{\s20\sbasedon0 Quote;}{\*\cs10 Default Paragraph Font;}}
{\*\listtable{\list\listtemplateid1\listhybrid{\listlevel\levelnfc23\levelstartat1{\leveltext\'01\u-3913 ?;}{\levelnumbers;}\f1\fi-360\li720}{\listlevel\levelnfc23{\leveltext\'01o;}{\levelnumbers;}\fi-360\li1440}\listid100}
{\list\listtemplateid2{\listlevel\levelnfc0\levelstartat1{\leveltext\'02\'00.;}{\levelnumbers\'01;}\fi-360\li720}{\listlevel\levelnfc4{\leveltext\'02\'01);}{\levelnumbers\'01;}\fi-360\li1440}\listid200}}
{\*\listoverridetable{\listoverride\listid100\listoverridecount0\ls1}{\listoverride\listid200\listoverridecount0\ls2}}
{\header\pard\plain Header text that must not appear\par}
\viewkind4\uc1
\pard\s15\sa200 Project \ldblquote Atlas\rdblquote  overview\par
\pard\s1\outlinelevel0\sb240\b\fs32 Background\b0\fs22\par
\pard\sa200 Plain text with \i italic\i0 , a \{brace\}, a backslash \\ and an em dash\emdash here.\par
\pard\sa200 Line one\line line two\tab tabbed.\par
\pard\sa200 Accents: caf\'e9, \u8364?uro, \uc2\u26085\'93\'fa\uc1  and \u-10179?\u-8704? done.\par
\pard\sa200 A link: {\field{\*\fldinst{HYPERLINK "https://example.com"}}{\fldrslt{\ul\cf1 example site}}} and a page {\field{\*\fldinst PAGE}{\fldrslt 3}}.\par
\pard\sa200 Note here{\super\chftn}{\footnote\pard\plain{\super\chftn} Footnote text that must not appear.}.\par
\pard\s2\outlinelevel1 Lists\par
{\listtext\f1\'b7\tab}\pard\ls1\ilvl0\fi-360\li720 First bullet\par
{\listtext\f1\'b7\tab}\pard\ls1\ilvl0\fi-360\li720 Second bullet\par
{\listtext o\tab}\pard\ls1\ilvl1\fi-360\li1440 Nested bullet\par
{\listtext 1.\tab}\pard\ls2\ilvl0\fi-360\li720 Step one\par
{\listtext 2.\tab}\pard\ls2\ilvl0\fi-360\li720 Step two\par
\pard\sa200 Between lists.\par
{\pntext\f1\'b7\tab}\pard{\*\pn\pnlvlblt\pnf1\pnindent0{\pntxtb\'b7}}\fi-360\li720 Old bullet\par
{\pntext 1.\tab}\pard{\*\pn\pnlvlbody\pndec\pnstart1{\pntxta.}}\fi-360\li720 Old number\par
\pard\s2\outlinelevel1 Table\par
\trowd\trgaph108\trleft0\cellx2000\cellx4000\cellx6000
\pard\intbl Region\cell Q1\cell Q2\cell\row
\trowd\trgaph108\trleft0\clvmgf\cellx2000\clmgf\cellx4000\clmrg\cellx6000
\pard\intbl North\cell Wide\cell\cell\row
\trowd\trgaph108\trleft0\clvmrg\cellx2000\cellx4000\cellx6000
\pard\intbl\cell 10\cell 12\par more\cell\row
\pard\sa200 {\pict\pngblip\picw10\pich10\picwgoal150\pichgoal150 89504e470d0a1a0a}\par
\pard\s20 A quoted remark.\par
{\*\unknowndest secret}\pard\v hidden text\v0 Visible end.\par
\pard\f2 code_like_text();\par
}
"""

CJK = (rb"{\rtf1\ansi\ansicpg932\deff0{\fonttbl{\f0\fnil\fcharset128 \'82\'6c\'82\'72 \'96\'be\'92\'a9;}"
       rb"{\f1\fnil\fcharset204 Arial Cyr;}{\f2\fnil\fcharset0 Arial;}}" b"\n"
       rb"\uc1\pard\f0 \'93\'fa\'96\'7b\'8c\'ea\'82\'cc\'95\'b6\'8f\'cd\'82\'c5\'82\'b7\'81\'42\par" b"\n"
       rb"\pard\f1 \'cf\'f0\'e8\'e2\'e5\'f2\f2  and \f0\uc2\u12371\'82\'b1\u12435\'82\'f1\uc1\par" b"\n"
       rb"\pard\f0\'83\'5c\'83\'74\'83\'67\par" b"\n}")


def main():
    d = sys.argv[1]
    open(os.path.join(d, "rtf_word.rtf"), "wb").write(WORD.encode("ascii"))
    open(os.path.join(d, "rtf_cjk.rtf"), "wb").write(CJK)
    with tempfile.TemporaryDirectory() as td:
        subprocess.run(["soffice", "--headless", "--convert-to", "rtf", "--outdir", td,
                        os.path.join(d, "report.docx")], check=True, capture_output=True)
        shutil.copy(os.path.join(td, "report.rtf"), os.path.join(d, "report.rtf"))


main()
