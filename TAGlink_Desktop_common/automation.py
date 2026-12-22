"""Automatic actions: rules that sound the buzzer or drive outputs when a tag
is read or an input changes.

The rules run in TAGlink, not in the reader: tags arrive through Main.handle_tag
and inputs are polled with GET_GPI while an input rule is on. Actions wait in
their own small outbox, one slot per output plus one for the buzzer, so a burst
of tags cannot build a backlog and Start/Stop (which empty Main.queue) cannot
lose them. Main.pump takes turns between that outbox and its own queue.
"""
import json
import time
from dataclasses import asdict, dataclass, field

from PySide6.QtCore import QObject, QTimer, Qt
from PySide6.QtWidgets import (
    QAbstractItemView, QCheckBox, QComboBox, QGridLayout, QHBoxLayout, QLabel,
    QDoubleSpinBox, QLineEdit, QSpinBox, QTableWidget, QTableWidgetItem
)

from ui_builder import _button, _card, _label, _table, empty_state, form_layout, section_divider

IO_COUNT = 4
TICK_MS = 50
POLL_SECONDS = 0.2            # how often the inputs are read while an input rule is on
SEEN_LIMIT = 4096             # tag IDs remembered per rule before old ones are dropped
BEEP_RANGE = (50, 10000)      # firmware limit: 10 s
PULSE_RANGE = (100, 60000)
AWAY_RANGE = (1, 3600)
REPEAT_RANGE = (300, 60000)
REPEAT_GAP_MS = 200           # shortest silence or off time between two repeats

EDGES = (('Turns on (high)', 'high'), ('Turns off (low)', 'low'), ('Changes either way', 'change'))
OUTPUT_ACTIONS = (('Leave as is', ''), ('Turn on (high)', 'high'), ('Turn off (low)', 'low'),
                  ('Toggle', 'toggle'), ('Turn on, then off', 'pulse'))


def _clamp(value, limits):
    return max(limits[0], min(limits[1], int(value)))


@dataclass
class Rule:
    trigger: str = 'tag'              # 'tag' or 'input'
    tag_prefix: str = ''              # empty = any tag
    repeat_ms: int = 1000             # run this often while tags are being read; 0 = once per tag
    away_seconds: int = 3             # once per tag: it counts again after this long unread
    input: int = 1
    edge: str = 'high'
    beep_ms: int = 0                  # 0 = no beep
    outputs: dict = field(default_factory=dict)   # {output number: OUTPUT_ACTIONS value}
    pulse_ms: int = 500
    enabled: bool = True

    @classmethod
    def from_dict(cls, data):
        """A rule from saved settings; raises ValueError when it makes no sense."""
        try:
            rule = cls(
                trigger=str(data['trigger']), tag_prefix=str(data.get('tag_prefix', '')).upper(),
                repeat_ms=int(data.get('repeat_ms', 1000)),
                away_seconds=_clamp(data.get('away_seconds', 3), AWAY_RANGE),
                input=int(data.get('input', 1)), edge=str(data.get('edge', 'high')),
                beep_ms=int(data.get('beep_ms', 0)),
                outputs={int(number): str(action) for number, action in data.get('outputs', {}).items() if action},
                pulse_ms=_clamp(data.get('pulse_ms', 500), PULSE_RANGE),
                enabled=bool(data.get('enabled', True)))
        except (AttributeError, KeyError, TypeError) as error:
            raise ValueError('incomplete rule') from error
        if rule.beep_ms:
            rule.beep_ms = _clamp(rule.beep_ms, BEEP_RANGE)
        if rule.repeat_ms:
            rule.repeat_ms = _clamp(rule.repeat_ms, REPEAT_RANGE)
        problem = rule.problem()
        if problem:
            raise ValueError(problem)
        return rule

    def problem(self):
        """Why the rule cannot be used, or an empty string."""
        if self.trigger not in ('tag', 'input') or self.edge not in [value for _, value in EDGES]:
            return 'Choose what starts the action.'
        if any(c not in '0123456789ABCDEF' for c in self.tag_prefix):
            return 'A tag ID uses only 0–9 and A–F.'
        if not 1 <= self.input <= IO_COUNT:
            return 'Choose an input from 1 to 4.'
        actions = [value for _, value in OUTPUT_ACTIONS if value]
        if any(not 1 <= number <= IO_COUNT or action not in actions for number, action in self.outputs.items()):
            return 'Choose what each output should do.'
        if not self.beep_ms and not self.outputs:
            return 'Choose a beep or at least one output.'
        return ''

    def interval_ms(self):
        """Time between repeats, long enough for the beep and the pulse to end first."""
        pulse = self.pulse_ms if 'pulse' in self.outputs.values() else 0
        return max(self.repeat_ms, max(self.beep_ms, pulse) + REPEAT_GAP_MS)

    def when_text(self):
        if self.trigger == 'tag':
            return f'Tag starting {self.tag_prefix} is read' if self.tag_prefix else 'Any tag is read'
        return f'Input {self.input} ' + {'high': 'turns on', 'low': 'turns off', 'change': 'changes'}[self.edge]

    def then_text(self):
        parts = [f'Beep {self.beep_ms} ms'] if self.beep_ms else []
        for number, action in sorted(self.outputs.items()):
            parts.append(f'Output {number} ' + {'high': 'on', 'low': 'off', 'toggle': 'toggles',
                                               'pulse': f'on for {self.pulse_ms} ms'}[action])
        text = ', '.join(parts)
        if self.trigger == 'tag' and self.repeat_ms:
            text += f' (every {self.interval_ms() / 1000:g} s)'
        return text


class AutomationController(QObject):
    def __init__(self, window):
        super().__init__(window)
        self.w = window
        self.rules = []
        self.seen = {}            # id(rule) -> {tag ID: when it was last read}
        self.repeated = {}        # id(rule) -> when a repeating tag rule last ran
        self.quiet = False        # the latest run was a repeat: keep its commands out of the log
        self.inputs = {}          # last known input levels; empty = the next reading is only a baseline
        self.levels = {}          # output levels wanted by the rules
        self.confirmed = {}       # output levels the reader acknowledged
        self.pulse_waiting = {}   # output -> ms, until the reader confirms the output is on
        self.pulse_off = {}       # output -> when to switch it off again
        self.outbox = {}          # 'BUZZER' or output number -> command to send
        self.inflight = ''        # the last command taken from here, until it is answered
        self.took_turn = False
        self.last_poll = 0.0
        self.inputs_supported = True
        self.warned = set()
        self.link = ''
        self.timer = QTimer(self)
        self.timer.setInterval(TICK_MS)
        self.timer.timeout.connect(self.tick)

    # ------------------------------------------------------------ commands
    @property
    def polling(self):
        """True while Main waits for the reply to one of our input readings."""
        return bool(self.inflight == 'GET_GPI' and self.w.pending and self.w.pending[0] == 'GET_GPI')

    def ready(self):
        w = self.w
        return bool(w.connected and not w.release_pending and not w.profile_error and not w.profile_check_pending
                    and w.network_dialog is None and not w.vswr_scanning and not w.firmware.busy
                    and not w.restart_requested and w.restart_deadline is None)

    def _poll_due(self):
        return (self.inputs_supported and self.enabled.isChecked() and not self.w.report
                and any(rule.enabled and rule.trigger == 'input' for rule in self.rules)
                and time.monotonic() - self.last_poll >= POLL_SECONDS)

    def waiting(self):
        return self.ready() and bool(self.outbox or self._poll_due())

    def next_command(self, queue):
        """The command to send now, or '' when it is the main queue's turn."""
        if not self.waiting() or (queue and (self.took_turn or queue[0] == 'STOP')):
            self.took_turn = False
            return ''
        self.took_turn = True
        if self.outbox:
            self.inflight = self.outbox.pop(next(iter(self.outbox)))
        else:
            self.last_poll = time.monotonic()
            self.inflight = 'GET_GPI'
        return self.inflight

    def on_reply(self, kind, data, command):
        """Main passes every reply; command is the one it answers, if any.
        Returns True when the reply belonged to an automatic action."""
        sent = self.inflight
        if not sent:
            return False
        base = sent.split(',', 1)[0]
        if base == 'GET_GPI' and kind == 'GPI':
            self.inflight = ''
            self.on_inputs(data)
            return True
        if not ((kind in ('OK', 'ERROR') and data == base) or (kind == 'ERROR' and command == sent)):
            return False
        self.inflight = ''
        if base == 'GET_GPI':
            self.inputs_supported = False
            self._report('This reader does not report its inputs, so input rules cannot run.')
        elif base == 'SET_BUZZER' and kind == 'ERROR':
            self._report('Automatic action: the reader did not sound the buzzer.')
        elif base == 'SET_GPO':
            number, level = (int(part) for part in sent.split(',')[1:3])
            if kind == 'OK':
                self.confirmed[number] = level
                self._start_pulse(number, level)
            else:
                self.pulse_waiting.pop(number, None)
                if number not in self.outbox:
                    self.levels[number] = self.confirmed.get(number, 0)
                self._report(f'Automatic action: output {number} was not changed. A timed output may still be running.')
        return True

    def on_timeout(self, command):
        if command != self.inflight:
            return
        self.inflight = ''
        if command.startswith('SET_GPO,'):
            # It may have reached the reader: a pulse must still be switched off.
            number, level = (int(part) for part in command.split(',')[1:3])
            self._start_pulse(number, level)

    def _start_pulse(self, number, level):
        if level and number in self.pulse_waiting:
            self.pulse_off[number] = time.monotonic() + self.pulse_waiting.pop(number) / 1000.0

    def tick(self):
        now = time.monotonic()
        if self.ready():
            for number in [n for n, deadline in self.pulse_off.items() if now >= deadline]:
                del self.pulse_off[number]
                self._set_output(number, 0)
        self.w.pump()

    # ------------------------------------------------------------ connection
    def on_connection(self, connected, detail=''):
        self.outbox.clear()
        self.pulse_waiting.clear()
        self.inflight = ''
        self.inputs = {}
        self.inputs_supported = True
        self.warned.clear()
        self.levels = dict(self.confirmed)
        if not connected:
            self.timer.stop()
            return
        if detail != self.link:       # maybe another reader: nothing is known about its outputs
            self.reset_outputs()
            self.link = detail
        self.timer.start()

    def reset_outputs(self):
        """Forget the outputs. They are all off after a reader restart."""
        for state in (self.levels, self.confirmed, self.pulse_waiting, self.pulse_off):
            state.clear()

    def release_commands(self):
        """Switch off pulsed outputs before TAGlink lets go of the reader."""
        numbers = sorted(set(self.pulse_off) | set(self.pulse_waiting))
        self.pulse_off.clear(); self.pulse_waiting.clear(); self.outbox.clear()
        for number in numbers:
            self.levels[number] = self.confirmed[number] = 0
        return [f'SET_GPO,{number},0,0' for number in numbers]

    def on_manual_output(self, command):
        """An output set by hand; a timed one returns to its old level by itself."""
        try:
            number, level, seconds = (int(part) for part in command.split(',')[1:4])
        except ValueError:
            return
        if seconds == 0:
            self.levels[number] = self.confirmed[number] = level
            self.pulse_off.pop(number, None); self.pulse_waiting.pop(number, None)
            self.outbox.pop(number, None)

    # ------------------------------------------------------------ triggers
    def on_tag(self, tag):
        if not self.enabled.isChecked():
            return
        now = time.monotonic()
        for rule in self.rules:
            if not rule.enabled or rule.trigger != 'tag' or not tag.epc.startswith(rule.tag_prefix):
                continue
            if rule.repeat_ms:
                # Timed per action, not per tag, so many tags give one steady signal.
                last = self.repeated.get(id(rule))
                interval = rule.interval_ms() / 1000.0
                if last is None or now - last >= interval:
                    self.repeated[id(rule)] = now
                    self.run(rule, f'tag {tag.epc}', last is not None and now - last < interval + 3)
                continue
            seen = self.seen.setdefault(id(rule), {})
            last = seen.get(tag.epc)
            seen[tag.epc] = now
            if last is None or now - last >= rule.away_seconds:
                if len(seen) > SEEN_LIMIT:
                    self.seen[id(rule)] = {epc: at for epc, at in seen.items() if now - at < rule.away_seconds}
                self.run(rule, f'tag {tag.epc}')

    def on_inputs(self, data):
        for number in range(1, IO_COUNT + 1):
            value = data.get(f'GPI{number}')
            if value not in ('0', '1'):
                continue
            level = int(value)
            before = self.inputs.get(number)
            self.inputs[number] = level
            if before is None or before == level or not self.enabled.isChecked():
                continue
            for rule in self.rules:
                if (rule.enabled and rule.trigger == 'input' and rule.input == number
                        and rule.edge in ('change', 'high' if level else 'low')):
                    self.run(rule, f'input {number} turned {"on" if level else "off"}')

    # ------------------------------------------------------------ actions
    def _forget(self, rule):
        self.seen.pop(id(rule), None)
        self.repeated.pop(id(rule), None)

    def run(self, rule, reason, quiet=False):
        capabilities = self.w.module_capabilities
        self.quiet = quiet
        if not quiet:
            self.w.log(f'Automatic action ({reason}): {rule.then_text()}')
        if rule.beep_ms:
            if str(capabilities.get('BUZZER', '1')) == '0':
                self._warn_once('This reader has no buzzer.')
            else:
                self.outbox['BUZZER'] = f'SET_BUZZER,{rule.beep_ms}'
        try:
            count = int(capabilities.get('GPO', IO_COUNT))
        except (TypeError, ValueError):
            count = IO_COUNT
        for number, action in sorted(rule.outputs.items()):
            if number > count:
                self._warn_once(f'This reader has no output {number}.')
            elif action == 'pulse':
                self._set_output(number, 1, rule.pulse_ms)
            else:
                self._set_output(number, {'high': 1, 'low': 0}.get(action, 1 - self.levels.get(number, 0)))
        self._show_last_run(rule)
        self.w.pump()

    def _set_output(self, number, level, pulse_ms=0):
        self.pulse_off.pop(number, None)
        self.pulse_waiting.pop(number, None)
        if pulse_ms:
            self.pulse_waiting[number] = pulse_ms
        self.levels[number] = level
        # Duration 0 on purpose: while a timed output runs, the firmware
        # refuses every other SET_GPO. TAGlink times its own pulses.
        self.outbox[number] = f'SET_GPO,{number},{level},0'

    def _report(self, message):
        self.w.log(message)
        self.w.statusBar().showMessage(message, 6000)

    def _warn_once(self, message):
        if message not in self.warned:
            self.warned.add(message)
            self._report(message)

    # ------------------------------------------------------------ page
    def build(self, layout, add_setup):
        """Editor on the left, the list of rules on the right."""
        setup, setup_layout = _card(self.w, 'Action', 'Choose what starts it, then what the reader should do.')
        form = self.form = form_layout()
        self.trigger = QComboBox(); self.trigger.addItem('A tag is read', 'tag'); self.trigger.addItem('An input changes', 'input')
        self.tag_prefix = QLineEdit(); self.tag_prefix.setPlaceholderText('Any tag'); self.tag_prefix.setMaxLength(124)
        self.tag_prefix.setToolTip('Only tags whose ID starts with this. Leave empty for any tag.')
        self.repeat = QComboBox(); self.repeat.addItem('Keep repeating', True); self.repeat.addItem('Act once per tag', False)
        self.repeat_every = QDoubleSpinBox(); self.repeat_every.setDecimals(1); self.repeat_every.setSingleStep(0.5)
        self.repeat_every.setRange(REPEAT_RANGE[0] / 1000, REPEAT_RANGE[1] / 1000); self.repeat_every.setValue(1.0); self.repeat_every.setSuffix(' s')
        self.repeat_every.setToolTip('Made longer when needed, so the beep and the timed outputs finish before the next repeat.')
        self.away = QSpinBox(); self.away.setRange(*AWAY_RANGE); self.away.setValue(3); self.away.setSuffix(' s away')
        self.away.setToolTip('A tag that stays in front of the antenna counts once. It counts again after it has not been read for this long.')
        self.input = QComboBox()
        for number in range(1, IO_COUNT + 1):
            self.input.addItem(f'Input {number}', number)
        self.edge = QComboBox()
        for text, value in EDGES:
            self.edge.addItem(text, value)
        self.trigger_fields = {'tag': [], 'input': []}
        form.addRow('When', self.trigger)
        for kind, text, widget in (('tag', 'Tag ID starts', self.tag_prefix), ('tag', 'While it is read', self.repeat),
                                   ('tag', 'Repeat every', self.repeat_every), ('tag', 'Same tag again', self.away),
                                   ('input', 'Input', self.input), ('input', 'Starts when it', self.edge)):
            label = QLabel(text)
            form.addRow(label, widget)
            self.trigger_fields[kind] += [label, widget]
        setup_layout.addLayout(form)
        setup_layout.addWidget(section_divider())

        actions = QGridLayout(); actions.setHorizontalSpacing(12); actions.setVerticalSpacing(8)
        self.beep = QCheckBox('Beep'); self.beep.setChecked(True)
        self.beep_ms = QSpinBox(); self.beep_ms.setRange(*BEEP_RANGE); self.beep_ms.setSingleStep(50); self.beep_ms.setValue(200); self.beep_ms.setSuffix(' ms')
        self.beep.toggled.connect(self.beep_ms.setEnabled)
        actions.addWidget(self.beep, 0, 0); actions.addWidget(self.beep_ms, 0, 1)
        self.output_actions = {}
        for number in range(1, IO_COUNT + 1):
            choice = QComboBox()
            for text, value in OUTPUT_ACTIONS:
                choice.addItem(text, value)
            choice.currentIndexChanged.connect(self._update_fields)
            self.output_actions[number] = choice
            actions.addWidget(QLabel(f'Output {number}'), number, 0); actions.addWidget(choice, number, 1)
        self.pulse_label = QLabel('Stay on for')
        self.pulse_ms = QSpinBox(); self.pulse_ms.setRange(*PULSE_RANGE); self.pulse_ms.setSingleStep(100); self.pulse_ms.setValue(500); self.pulse_ms.setSuffix(' ms')
        actions.addWidget(self.pulse_label, IO_COUNT + 1, 0); actions.addWidget(self.pulse_ms, IO_COUNT + 1, 1)
        actions.setColumnStretch(1, 1)
        setup_layout.addLayout(actions)
        self.problem = _label('', 'StatusLine', True); self.problem.hide()
        setup_layout.addWidget(self.problem)
        self.add_button = _button('Add action', self.add_rule, 'Primary')
        self.save_button = _button('Save changes', self.save_rule)
        setup_layout.addWidget(self.add_button); setup_layout.addWidget(self.save_button)
        setup_layout.addStretch(1)
        add_setup(layout, setup)

        results, results_layout = _card(self.w)
        head = QHBoxLayout(); head.setSpacing(8)
        head.addWidget(self.w.sec('Your actions')); head.addStretch(1)
        self.test_button = _button('Try it now', self.test_rule, 'Quiet')
        self.test_button.setToolTip('Run the selected action once on the connected reader.')
        self.delete_button = _button('Delete', self.delete_rule, 'Danger')
        head.addWidget(self.test_button); head.addWidget(self.delete_button)
        results_layout.addLayout(head)
        self.enabled = QCheckBox('Run automatic actions'); self.enabled.setChecked(True)
        self.enabled.toggled.connect(self.store)
        results_layout.addWidget(self.enabled)
        self.table = QTableWidget(0, 4)
        _table(self.table, ['On', 'When', 'Then', 'Last run'], 3)
        self.table.setEditTriggers(QAbstractItemView.NoEditTriggers)
        self.table.itemSelectionChanged.connect(self._load_selected)
        self.table.itemChanged.connect(self._toggle_rule)
        empty_state(self.table, 'Choose what should happen, then select Add action.')
        results_layout.addWidget(self.table, 1)
        results_layout.addWidget(_label(
            'Actions run while TAGlink is open and connected. Inputs are checked about five times a second, '
            'so a shorter signal can be missed.', 'CardHint', True))
        layout.addWidget(results, 1)

        self.trigger.currentIndexChanged.connect(self._update_fields)
        self.repeat.currentIndexChanged.connect(self._update_fields)
        self._update_fields()
        self.restore()

    def _update_fields(self, *_):
        for kind, widgets in self.trigger_fields.items():
            for widget in widgets:
                wanted = kind == self.trigger.currentData()
                if widget in (self.repeat_every, self.form.labelForField(self.repeat_every)):
                    wanted = wanted and self.repeat.currentData()
                elif widget in (self.away, self.form.labelForField(self.away)):
                    wanted = wanted and not self.repeat.currentData()
                widget.setVisible(wanted)
        pulse = any(choice.currentData() == 'pulse' for choice in self.output_actions.values())
        self.pulse_label.setVisible(pulse); self.pulse_ms.setVisible(pulse)

    def _selected(self):
        rows = self.table.selectionModel().selectedRows()
        return rows[0].row() if rows else -1

    def _form_rule(self):
        rule = Rule(
            trigger=self.trigger.currentData(),
            tag_prefix=self.w.normalize_hex(self.tag_prefix.text()),
            repeat_ms=round(self.repeat_every.value() * 1000) if self.repeat.currentData() else 0,
            away_seconds=self.away.value(), input=self.input.currentData(), edge=self.edge.currentData(),
            beep_ms=self.beep_ms.value() if self.beep.isChecked() else 0,
            outputs={number: choice.currentData() for number, choice in self.output_actions.items() if choice.currentData()},
            pulse_ms=self.pulse_ms.value())
        problem = rule.problem()
        self.problem.setText(problem); self.problem.setVisible(bool(problem))
        return None if problem else rule

    def add_rule(self):
        rule = self._form_rule()
        if rule:
            self.rules.append(rule)
            self.store()
            self._show_rules(len(self.rules) - 1)

    def save_rule(self):
        row = self._selected()
        rule = self._form_rule() if row >= 0 else None
        if rule:
            rule.enabled = self.rules[row].enabled
            self._forget(self.rules[row])
            self.rules[row] = rule
            self.store()
            self._show_rules(row)

    def delete_rule(self):
        row = self._selected()
        if row >= 0:
            self._forget(self.rules.pop(row))
            self.store()
            self._show_rules(min(row, len(self.rules) - 1))

    def test_rule(self):
        row = self._selected()
        if row < 0:
            return
        if not self.ready():
            self.w.statusBar().showMessage('Connect to a reader and wait for its current task to finish.', 4000)
            return
        self.run(self.rules[row], 'tried by hand')

    def _toggle_rule(self, item):
        if item.column() == 0:
            self.rules[item.row()].enabled = item.checkState() == Qt.Checked
            self.store()

    def _load_selected(self):
        row = self._selected()
        for button in (self.save_button, self.test_button, self.delete_button):
            button.setEnabled(row >= 0)
        if row < 0:
            return
        rule = self.rules[row]
        self.trigger.setCurrentIndex(self.trigger.findData(rule.trigger))
        self.tag_prefix.setText(rule.tag_prefix); self.away.setValue(rule.away_seconds)
        self.repeat.setCurrentIndex(self.repeat.findData(bool(rule.repeat_ms)))
        if rule.repeat_ms:
            self.repeat_every.setValue(rule.repeat_ms / 1000)
        self.input.setCurrentIndex(self.input.findData(rule.input)); self.edge.setCurrentIndex(self.edge.findData(rule.edge))
        self.beep.setChecked(bool(rule.beep_ms))
        if rule.beep_ms:
            self.beep_ms.setValue(rule.beep_ms)
        for number, choice in self.output_actions.items():
            choice.setCurrentIndex(choice.findData(rule.outputs.get(number, '')))
        self.pulse_ms.setValue(rule.pulse_ms)
        self.problem.hide()

    def _show_rules(self, select=-1):
        self.table.blockSignals(True)
        self.table.setRowCount(0)
        for row, rule in enumerate(self.rules):
            self.table.insertRow(row)
            check = QTableWidgetItem()
            check.setFlags(Qt.ItemIsEnabled | Qt.ItemIsSelectable | Qt.ItemIsUserCheckable)
            check.setCheckState(Qt.Checked if rule.enabled else Qt.Unchecked)
            check.setToolTip('Turn this action on or off')
            self.table.setItem(row, 0, check)
            for column, text in ((1, rule.when_text()), (2, rule.then_text()), (3, '–')):
                item = QTableWidgetItem(text); item.setToolTip(text)
                self.table.setItem(row, column, item)
        self.table.blockSignals(False)
        if select >= 0:
            self.table.selectRow(select)
        self._load_selected()

    def _show_last_run(self, rule):
        for row, listed in enumerate(self.rules):
            if listed is rule and self.table.item(row, 3):
                self.table.item(row, 3).setText(time.strftime('%H:%M:%S'))

    # ------------------------------------------------------------ saved rules
    def store(self, *_):
        self.w.settings.setValue('automation_enabled', self.enabled.isChecked())
        self.w.settings.setValue('automation_rules', json.dumps([asdict(rule) for rule in self.rules]))

    def restore(self):
        try:
            saved = json.loads(self.w.settings.value('automation_rules', '[]', type=str) or '[]')
        except ValueError:
            saved = []
        for data in saved if isinstance(saved, list) else []:
            try:
                self.rules.append(Rule.from_dict(data))
            except ValueError:
                continue      # written by another version: skip it, keep the rest
        self.enabled.blockSignals(True)
        self.enabled.setChecked(self.w.settings.value('automation_enabled', True, type=bool))
        self.enabled.blockSignals(False)
        self._show_rules()
