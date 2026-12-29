from docx import Document
from docx.shared import Inches, Pt, RGBColor
from docx.oxml import OxmlElement
from docx.oxml.ns import qn
from pathlib import Path

out = Path(__file__).parent
doc = Document()
sec = doc.sections[0]
sec.top_margin = sec.bottom_margin = Inches(.65)
sec.left_margin = sec.right_margin = Inches(.65)
normal = doc.styles['Normal']
normal.font.name = 'Calibri'
normal.font.size = Pt(10)
normal.paragraph_format.space_after = Pt(6)
for name in ['Title', 'Heading 1', 'Heading 2']:
    doc.styles[name].font.color.rgb = RGBColor(0,0,0)
doc.styles['Title'].font.size = Pt(24)
doc.styles['Heading 1'].font.size = Pt(16)

def table(rows):
    t = doc.add_table(rows=1, cols=3)
    t.autofit = False
    widths = [1.62, 1.45, 3.73]
    for c,w in zip(t.columns,widths): c.width = Inches(w)
    for c,text in zip(t.rows[0].cells,['Parameter','Current value','Possible values and explanation']): c.text = text
    h = OxmlElement('w:tblHeader'); t.rows[0]._tr.get_or_add_trPr().append(h)
    for row in rows:
        cells = t.add_row().cells
        for c,text in zip(cells,row): c.text = text
    for i,row in enumerate(t.rows):
        trpr=row._tr.get_or_add_trPr(); trpr.append(OxmlElement('w:cantSplit'))
        for j,c in enumerate(row.cells):
            c.width = Inches(widths[j])
            c.vertical_alignment = 1
            pr=c._tc.get_or_add_tcPr()
            shade=OxmlElement('w:shd'); shade.set(qn('w:fill'),'203D56' if i==0 else ('F2F5F7' if i%2 else 'FFFFFF')); pr.append(shade)
            margins=OxmlElement('w:tcMar')
            for edge in ['top','left','bottom','right']:
                e=OxmlElement('w:'+edge); e.set(qn('w:w'),'90'); e.set(qn('w:type'),'dxa'); margins.append(e)
            pr.append(margins)
            borders=OxmlElement('w:tcBorders')
            for edge in ['top','left','bottom','right']:
                e=OxmlElement('w:'+edge); e.set(qn('w:val'),'single'); e.set(qn('w:sz'),'4'); e.set(qn('w:color'),'D9D9D9'); borders.append(e)
            pr.append(borders)
            for p in c.paragraphs:
                p.paragraph_format.space_after=Pt(3)
                p.paragraph_format.line_spacing=1.0
                for r in p.runs:
                    r.font.size=Pt(10)
                    if i==0: r.bold=True; r.font.color.rgb=RGBColor(255,255,255)

doc.add_heading('Device status parameter reference',0)
doc.add_paragraph('This guide explains the device status fields, their current values and their possible values. The supplied status shows maintenance mode active, provisioning incomplete and telemetry publishing paused.')
doc.add_heading('Network',1)
doc.add_paragraph('Wi-Fi is selected. During maintenance, current connection flags are unavailable and the last recorded internet result is shown separately.')
table([
('activeMode','WIFI','WIFI: Wi-Fi mode.\nSIM: cellular network mode.'),
('state','paused_for_maintenance','connected: network connected.\nconnecting: attempting connection.\npaused_for_maintenance: networking paused.'),
('connected','null','true: connected.\nfalse: disconnected.\nnull: current status unavailable during maintenance.'),
('internetStatus','not_checked_during_maintenance','available: reachability verified through MQTT.\nnot_verified: network connected but MQTT disconnected; internet availability is unconfirmed.\nnetwork_disconnected: no network connection.\nnot_checked_during_maintenance: checks paused.'),
('mqttConnected','null','true: connected to the MQTT messaging server.\nfalse: disconnected.\nnull: current status unavailable during maintenance.'),
('lastKnownInternetStatus','network_disconnected','available, not_verified or network_disconnected: last recorded result, with meanings as above.\nnot_checked: no previous result exists.\nThis field is included during maintenance.'),
('lastCheckedAtUptimeMs','2268633','A non-negative integer: device uptime in milliseconds at the last check. Current value is about 37 minutes 49 seconds after startup.\nnull: no previous check exists.\nIncluded during maintenance; not the age of the result.')])
doc.add_page_break()
doc.add_heading('Time and device',1)
table([
('time.synced','false','true: device time is available.\nfalse: device time has not synchronized.'),
('time.timezone','+05:30','Timezone offset string. Example: +05:30 is Indian Standard Time; +00:00 is UTC.'),
('time.dateTime','null','Date and time string in YYYY-MM-DDTHH:mm:ss followed by the timezone offset.\nExample: 2026-12-08T14:30:00+05:30.\nnull: time unavailable.'),
('device.maintenanceMode','true','true: maintenance active.\nfalse: maintenance inactive.'),
('device.provisioned','false','true: provisioning completed.\nfalse: required setup or registration incomplete.')])
doc.add_heading('Telemetry',1)
doc.add_paragraph('Telemetry is device data sent to the server. The intervals below are configuration values; publishing is currently paused. All intervals are in milliseconds.')
table([
('publishingState','paused_for_maintenance','active: MQTT connected and publishing enabled.\nwaiting_for_mqtt: waiting for MQTT connectivity.\npaused_for_maintenance: publishing paused.'),
('diagnostics.enabled','true','true: diagnostic reporting enabled.\nfalse: diagnostic reporting disabled.\nDiagnostics support device health monitoring and troubleshooting. Specific measurements are not listed in this status.'),
('diagnostics.intervalMs','60000','Configured numeric interval between diagnostic reports.\n60000 milliseconds = 60 seconds.'),
('counters.intervalMs','10000','Configured numeric interval between counter reports.\n10000 milliseconds = 10 seconds.\nPublishing also requires valid machine responses.'),
('heartbeat.intervalMs','5000','Configured numeric interval between heartbeat messages, which indicate device activity and communication.\n5000 milliseconds = 5 seconds.')])
doc.add_paragraph('Reading the values: null means unavailable, not false. Internet status is inferred from network and MQTT connectivity; the status request performs no separate internet probe. Reporting intervals do not have a fixed list of values.', style=None)
doc.save(out/'Device_Status_Parameter_Reference.docx')
