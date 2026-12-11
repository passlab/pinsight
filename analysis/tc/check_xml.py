#!/usr/bin/env python3
"""Check TraceCompass XML analyses against the records PInsight writes.

An XML analysis names events and reads their fields. When a record loses or
renames a field, the analysis keeps loading in TraceCompass and the state
changes that used the field have no effect, which is hard to see in a view.
This script finds them before that: for every event handler, and for every
transition of a pattern, the fields it reads (directly, or through a
<location>, a <test> or an <action>) must be fields of the event's record.

usage: check_xml.py (--trace TRACE_DIR | --metadata FILE) XML [XML ...]

  --trace DIR      a CTF trace written with the library to check against. Its
                   metadata has the declaration of every event of every
                   provider the traced program had and the session enabled
                   (enable '*pinsight*'), also of events that were never
                   written. babeltrace2 must be on the PATH.
  --metadata FILE  the same metadata as text
                   (babeltrace2 --output-format=ctf-metadata DIR > FILE)

An event of the XML that the metadata does not have is reported per provider
as "not in this trace" and is not an error: a build without HIP has no HIP
events, and lttng_ust_statedump is LTTng's own provider.

Exit status: 0 if no handler reads a field its record lacks, 1 otherwise.
Not checked: what a view shows. That needs TraceCompass.
"""
import collections
import re
import subprocess
import sys
import xml.etree.ElementTree as ET

# Not fields of the payload: LTTng's contexts (context._vtid, ...) and the
# CPU of the record, which TraceCompass provides for every event.
def is_payload_field(name):
    return not name.startswith('context.') and name != 'cpu'


def records_of(metadata_text):
    """{event name: set of its payload field names}"""
    events = {}
    for m in re.finditer(r'event \{(.*?)\n\};', metadata_text, re.S):
        body = m.group(1)
        name = re.search(r'name = "([^"]+)"', body)
        if name:
            events[name.group(1)] = set(re.findall(r'\b_(\w+)(?:\[[^\]]*\])?;', body))
    return events


def fields_under(el, locations, seen=()):
    """The event fields an element reads, following <location> references."""
    out = set()
    for e in el.iter():
        if e.get('type') == 'eventField' and e.get('value'):
            out.add(e.get('value'))
        elif e.get('type') == 'location' and e.get('value') in locations \
                and e.get('value') not in seen:
            out |= fields_under(locations[e.get('value')], locations,
                                seen + (e.get('value'),))
    return {f for f in out if is_payload_field(f)}


def check(path, events):
    root = ET.parse(path).getroot()
    locations = {loc.get('id'): loc for loc in root.iter('location')}
    named = {}                      # <test id> and <action id> of patterns
    for tag in ('test', 'action'):
        for el in root.iter(tag):
            if el.get('id'):
                named[el.get('id')] = el
    uses = []                       # (what, event name pattern, fields read)
    for eh in root.iter('eventHandler'):
        uses.append(('handler', eh.get('eventName'), fields_under(eh, locations)))
    for tr in root.iter('transition'):
        if not tr.get('event'):
            continue
        fields = set()
        for attr in ('cond', 'action'):
            for ident in re.findall(r'\w+', tr.get(attr) or ''):
                if ident in named:
                    fields |= fields_under(named[ident], locations)
        uses.append(('transition', tr.get('event'), fields))

    missing = collections.defaultdict(set)   # event -> fields its record lacks
    absent = collections.Counter()           # provider -> events not in the trace
    for what, pattern, fields in uses:
        rx = re.compile('^' + re.escape(pattern).replace(r'\*', '.*') + '$')
        match = [e for e in events if rx.match(e)]
        if not match:
            absent[pattern.split(':')[0]] += 1
            continue
        for e in match:
            if fields - events[e]:
                missing[e] |= fields - events[e]
    print(f"{path}: {len(uses)} event handlers and transitions, "
          f"{len(missing)} read a field their record does not have")
    for e, f in sorted(missing.items()):
        print(f"  {e}: no field {', '.join(sorted(f))}")
    for prov, n in sorted(absent.items()):
        print(f"  not in this trace, not checked: {n} of provider {prov}")
    return len(missing)


def main(argv):
    if len(argv) < 3 or argv[0] not in ('--trace', '--metadata'):
        print(__doc__)
        return 2
    if argv[0] == '--trace':
        text = subprocess.run(['babeltrace2', '--output-format=ctf-metadata', argv[1]],
                              capture_output=True, text=True).stdout
    else:
        text = open(argv[1]).read()
    events = records_of(text)
    if not events:
        print(f"no event declaration found in {argv[1]}")
        return 2
    bad = sum(check(x, events) for x in argv[2:])
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
