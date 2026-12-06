import datetime, sys
from docx import Document
from docx.shared import Pt
out = sys.argv[1]

d = Document()
d.add_heading("Quarterly Report", 0)          # Title style
d.add_paragraph("An introduction with a tab\there and a\nline break.")
d.add_heading("Results", 1)
d.add_paragraph("Revenue grew in every region.")
d.add_paragraph("First bullet", style="List Bullet")
d.add_paragraph("Second bullet", style="List Bullet")
d.add_paragraph("Nested bullet", style="List Bullet 2")
d.add_paragraph("Step one", style="List Number")
d.add_paragraph("Step two", style="List Number")
d.add_heading("Table", 2)
t = d.add_table(rows=3, cols=3)
t.cell(0,0).text = "Region"; t.cell(0,1).text = "Q1"; t.cell(0,2).text = "Q2"
t.cell(1,0).text = "North"; t.cell(1,1).text = "10"; t.cell(1,2).text = "12"
a = t.cell(2,0).merge(t.cell(2,1)); a.text = "Merged"; t.cell(2,2).text = "7"
d.add_paragraph("日本語の段落です。絵文字😀も。")
d.add_heading("Deep heading", 3)
d.add_paragraph("snake_case & <angle>")
d.save(out + "/report.docx")

import openpyxl
wb = openpyxl.Workbook()
ws = wb.active; ws.title = "Sales"
ws.append(["Item", "Qty", "Price", "Date"])
ws.append(["Widget", 3, 1.5, datetime.date(2024, 3, 15)])
ws.append(["Gadget", 10, 12.25, datetime.datetime(2024, 12, 31, 13, 45, 0)])
ws["F5"] = "far cell"
ws.merge_cells("A6:B6"); ws["A6"] = "merged"
ws["C6"] = True
ws2 = wb.create_sheet("Notes")
ws2["B2"] = "東京"
ws2["C2"] = 0.1
ws2["B3"] = "=1+1"
wb.create_sheet("Empty")
wb.save(out + "/sales.xlsx")

from pptx import Presentation
from pptx.util import Inches
p = Presentation()
s = p.slides.add_slide(p.slide_layouts[0])
s.shapes.title.text = "Deck Title"
s.placeholders[1].text = "A subtitle"
s = p.slides.add_slide(p.slide_layouts[1])
s.shapes.title.text = "Agenda"
tf = s.placeholders[1].text_frame
tf.text = "Point one"
para = tf.add_paragraph(); para.text = "Sub point"; para.level = 1
para = tf.add_paragraph(); para.text = "Point two"
s = p.slides.add_slide(p.slide_layouts[5])
s.shapes.title.text = "Numbers"
tbl = s.shapes.add_table(2, 2, Inches(1), Inches(2), Inches(4), Inches(1)).table
tbl.cell(0,0).text = "Key"; tbl.cell(0,1).text = "Value"
tbl.cell(1,0).text = "a"; tbl.cell(1,1).text = "1"
tb = s.shapes.add_textbox(Inches(1), Inches(4), Inches(4), Inches(1))
tb.text_frame.text = "Free text box"
p.save(out + "/deck.pptx")
