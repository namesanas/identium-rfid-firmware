"""Automatic actions through the real main window and a simulated reader."""
import os
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from PySide6.QtCore import QObject, QSettings, QTimer, Signal
from PySide6.QtWidgets import QApplication

import main
from automation import Rule

app = QApplication.instance() or QApplication([])


class FakeReader(QObject):
    """Stands in for SerialManager; answers like the IF9D firmware."""
    state_signal = Signal(bool, str)
    line_signal = Signal(str)
    raw_signal = Signal(bytes)
    error_signal = Signal(str)
    tx_signal = Signal(str)

    def __init__(self):
        super().__init__()
        self.sent = []
        self.inputs = [0, 0, 0, 0]
        self.outputs = [0, 0, 0, 0]
        self.beeps = 0
        self.refuse_outputs = False
        self.has_inputs = True

    @staticmethod
    def ports():
        return []

    def send(self, command):
        self.sent.append(command)
        self.tx_signal.emit(command)
        QTimer.singleShot(1, lambda: self.reply(self.answer(command)))

    def reply(self, line):
        self.raw_signal.emit(line.encode() + b'\r\n')
        self.line_signal.emit(line)

    def answer(self, command):
        base, *args = command.split(',')
        if base == 'GET_GPI':
            if not self.has_inputs:
                return 'ERROR,INVALID_COMMAND'
            return 'GPI,' + ','.join(f'GPI{n}={v}' for n, v in enumerate(self.inputs, 1))
        if base == 'SET_GPO':
            if self.refuse_outputs:
                return 'ERROR,SET_GPO'
            self.outputs[int(args[0]) - 1] = int(args[1])
        if base == 'SET_BUZZER':
            self.beeps += 1
        if base == 'GET_VERSION':
            return 'VERSION,FWVER=1'
        if base == 'GET_CAPABILITIES':
            return 'CAPABILITIES,GPI=4,GPO=3,BUZZER=1'
        return 'OK,' + base

    def disconnect(self):
        pass

    def close(self):
        pass


class AutomationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # One window for all tests: each new one restyles every open window.
        ini = os.path.join(tempfile.mkdtemp(prefix='taglink_auto_'), 'settings.ini')
        with (patch.object(main, 'SerialManager', FakeReader), patch.object(main.Main, 'refresh_ports'),
              patch.object(main, 'QSettings', lambda *a: QSettings(ini, QSettings.IniFormat))):
            cls.window = main.Main()
        cls.window.port_timer.stop(); cls.window.status_timer.stop()
        cls.window.reconnect.setChecked(False)
        cls.reader = cls.window.io
        cls.auto = cls.window.automation

    def setUp(self):
        reader = self.reader
        reader.inputs = [0, 0, 0, 0]; reader.outputs = [0, 0, 0, 0]; reader.beeps = 0
        reader.refuse_outputs = False; reader.has_inputs = True
        self.auto.rules.clear(); self.auto.seen.clear(); self.auto.repeated.clear(); self.auto.reset_outputs()
        self.auto.enabled.setChecked(True)
        self.auto.store(); self.auto._show_rules()
        self.window.clear_log(); self.window.release_pending = False
        self.connect()

    def tearDown(self):
        self.window.set_inventory(False)
        self.window.on_state(False, '')

    def restored_rules(self):
        """The rules a freshly started TAGlink would load."""
        self.auto.rules.clear()
        self.auto.restore()
        return list(self.auto.rules)

    def connect(self, detail='COM9 @ 115200'):
        with patch.object(self.window, 'request_info_staged'):
            self.window.on_state(True, detail)
            self.spin(0.55)    # the start-up query is scheduled 500 ms after connecting
        self.window.profile_check_pending = False
        self.window.module_capabilities = {'GPO': '3', 'BUZZER': '1'}
        self.reader.sent.clear()

    def spin(self, seconds=0.3):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            app.processEvents()
            time.sleep(0.002)

    def until(self, condition, seconds=3.0):
        end = time.monotonic() + seconds
        while not condition() and time.monotonic() < end:
            self.spin(0.01)
        self.assertTrue(condition())

    def rule(self, **fields):
        rule = Rule.from_dict(fields)
        self.auto.rules.append(rule)
        self.auto._show_rules()
        return rule

    def tag(self, epc='E2001122'):
        self.reader.reply(f'TAG,EPC={epc},RSSI=-40,ANT=1,FREQ=865700,TIME=1')

    def test_tag_beeps_and_toggles_once_per_visit(self):
        self.rule(trigger='tag', beep_ms=200, outputs={1: 'toggle'}, repeat_ms=0, away_seconds=1)
        for _ in range(20):
            self.tag()
        self.spin()
        self.assertEqual(self.reader.sent, ['SET_BUZZER,200', 'SET_GPO,1,1,0'])
        self.spin(1.0)
        self.tag()
        self.spin()
        self.assertEqual(self.reader.sent[2:], ['SET_BUZZER,200', 'SET_GPO,1,0,0'])

    def test_action_repeats_while_tags_are_read(self):
        # As saved before repeating existed: such a rule must repeat too.
        rule = self.rule(trigger='tag', beep_ms=200, outputs={1: 'pulse'}, pulse_ms=300, away_seconds=3)
        self.assertEqual(rule.repeat_ms, 1000)
        rule.repeat_ms = 500
        self.window.set_inventory(True)
        levels = []
        end = time.monotonic() + 2.8
        while time.monotonic() < end:
            self.tag('E2000001'); self.tag('E2000002')
            self.spin(0.03)
            if not levels or levels[-1] != self.reader.outputs[0]:
                levels.append(self.reader.outputs[0])
        self.assertIn(self.reader.beeps, (5, 6))
        self.assertGreaterEqual(levels.count(1), 5)     # really goes off between repeats
        self.assertGreaterEqual(levels.count(0), 5)
        self.assertEqual(self.window.event_log.toPlainText().count('Automatic action'), 1)
        self.assertLessEqual(self.window.event_log.toPlainText().count('SET_BUZZER'), 2)
        self.spin(0.8)                                  # no more tags
        beeps = self.reader.beeps
        self.spin(0.8)
        self.assertEqual((self.reader.beeps, self.reader.outputs[0]), (beeps, 0))

    def test_repeat_waits_for_beep_and_pulse_to_end(self):
        rule = Rule(beep_ms=2000, outputs={1: 'pulse'}, pulse_ms=500, repeat_ms=1000)
        self.assertEqual(rule.interval_ms(), 2200)
        self.assertIn('(every 2.2 s)', rule.then_text())

    def test_tag_filter_and_switches(self):
        rule = self.rule(trigger='tag', tag_prefix='e200', beep_ms=100)
        self.tag('AABB'); self.spin(0.1)
        rule.enabled = False
        self.tag('E2000001'); self.spin(0.1)
        rule.enabled = True
        self.auto.enabled.setChecked(False)
        self.tag('E2000002'); self.spin(0.1)
        self.assertEqual(self.reader.sent, [])
        self.auto.enabled.setChecked(True)
        self.tag('E2000003'); self.spin(0.1)
        self.assertEqual(self.reader.beeps, 1)

    def test_burst_of_tags_leaves_no_backlog(self):
        self.rule(trigger='tag', beep_ms=100, outputs={1: 'toggle'}, repeat_ms=0)
        for number in range(51):
            self.tag(f'E2{number:06X}')
        self.spin()
        self.assertLess(len(self.reader.sent), 8)
        self.assertEqual(self.reader.outputs[0], 1)     # 51 toggles end switched on

    def test_input_edges_during_scanning(self):
        self.rule(trigger='input', input=2, edge='high', beep_ms=300, outputs={2: 'high'})
        self.rule(trigger='input', input=2, edge='low', outputs={2: 'low'})
        self.reader.inputs[1] = 1
        self.window.set_inventory(True)
        self.spin(0.5)
        self.assertEqual(self.reader.beeps, 0)          # already on when TAGlink connected
        self.reader.inputs[1] = 0; self.spin(0.5)
        self.reader.inputs[1] = 1
        self.until(lambda: self.reader.outputs[1] == 1 and self.reader.beeps == 1)
        self.reader.inputs[1] = 0
        self.until(lambda: self.reader.outputs[1] == 0)
        self.assertEqual(self.reader.beeps, 1)
        self.assertEqual(self.window.gpi_labels[1].text(), 'Input 2: 0')
        for view in (self.window.event_log, self.window.raw, self.window.responses):
            self.assertNotIn('GPI', view.toPlainText())

    def test_inputs_are_only_read_when_a_rule_needs_them(self):
        self.rule(trigger='tag', beep_ms=100)
        self.spin(0.5)
        self.assertEqual(self.reader.sent, [])

    def test_reader_without_inputs_is_asked_once(self):
        self.reader.has_inputs = False
        self.rule(trigger='input', beep_ms=100)
        self.spin(0.7)
        self.assertEqual(self.reader.sent, ['GET_GPI'])

    def test_pulse_switches_off_and_disconnect_ends_it_early(self):
        rule = self.rule(trigger='tag', outputs={3: 'pulse'}, pulse_ms=300)
        self.auto.run(rule, 'test')
        self.until(lambda: self.reader.outputs[2] == 1)
        self.spin(0.15)
        self.assertEqual(self.reader.outputs[2], 1)
        self.until(lambda: self.reader.outputs[2] == 0)
        rule.pulse_ms = 5000
        self.auto.run(rule, 'test')
        self.until(lambda: self.reader.outputs[2] == 1)
        self.window.toggle()
        self.assertEqual(self.reader.sent[-2:], ['SET_GPO,3,0,0', 'RELEASE'])

    def test_actions_survive_start_and_stop(self):
        rule = self.rule(trigger='tag', beep_ms=100, outputs={1: 'high'})
        self.window.enqueue('GET_POWER')
        self.auto.run(rule, 'test')
        self.window.stop_inv()
        self.until(lambda: self.reader.beeps == 1 and self.reader.outputs[0] == 1)
        self.assertIn('STOP', self.reader.sent)

    def test_main_queue_is_not_starved_by_input_readings(self):
        self.rule(trigger='input', beep_ms=100)
        self.auto.outbox.update({1: 'SET_GPO,1,1,0', 2: 'SET_GPO,2,1,0', 3: 'SET_GPO,3,1,0'})
        self.window.enqueue('GET_SERIAL')
        self.spin(0.3)
        self.assertLess(self.reader.sent.index('GET_SERIAL'), 2)

    def test_refused_output_keeps_the_toggle_state(self):
        rule = self.rule(trigger='tag', outputs={1: 'toggle'})
        self.reader.refuse_outputs = True
        self.auto.run(rule, 'test'); self.spin(0.2)
        self.reader.refuse_outputs = False
        self.auto.run(rule, 'test'); self.spin(0.2)
        self.assertEqual(self.reader.sent, ['SET_GPO,1,1,0', 'SET_GPO,1,1,0'])

    def test_toggle_follows_manual_output(self):
        self.window.enqueue('SET_GPO,1,1,0'); self.spin(0.2)
        self.auto.run(self.rule(trigger='tag', outputs={1: 'toggle'}), 'test'); self.spin(0.2)
        self.assertEqual(self.reader.outputs[0], 0)

    def test_missing_output_and_buzzer_are_not_sent(self):
        self.window.module_capabilities = {'GPO': '3', 'BUZZER': '0'}
        self.auto.run(self.rule(trigger='tag', beep_ms=100, outputs={4: 'high'}), 'test')
        self.spin(0.2)
        self.assertEqual(self.reader.sent, [])

    def test_editor_saves_rules_for_the_next_start(self):
        auto = self.auto
        auto.beep.setChecked(False)
        auto.add_rule()
        self.assertEqual(auto.rules, [])                # nothing to do: refused with a message
        self.assertFalse(auto.problem.isHidden())
        auto.trigger.setCurrentIndex(auto.trigger.findData('input'))
        auto.input.setCurrentIndex(2)
        auto.output_actions[1].setCurrentIndex(auto.output_actions[1].findData('pulse'))
        auto.add_rule()
        self.assertEqual(auto.table.item(0, 1).text(), 'Input 3 turns on')
        auto.beep.setChecked(True)
        auto.save_rule()
        self.assertEqual(auto.table.item(0, 2).text(), 'Beep 200 ms, Output 1 on for 500 ms')
        expected = list(auto.rules)
        self.assertEqual(self.restored_rules(), expected)
        auto.trigger.setCurrentIndex(auto.trigger.findData('tag'))
        auto.repeat.setCurrentIndex(auto.repeat.findData(False))
        self.assertTrue(auto.repeat_every.isHidden()); self.assertFalse(auto.away.isHidden())
        auto.add_rule()
        self.assertEqual(self.restored_rules()[-1].repeat_ms, 0)
        auto.repeat.setCurrentIndex(auto.repeat.findData(True)); auto.repeat_every.setValue(1.5)
        self.assertFalse(auto.repeat_every.isHidden()); self.assertTrue(auto.away.isHidden())
        auto.add_rule()
        self.assertEqual(self.restored_rules()[-1].repeat_ms, 1500)
        del auto.rules[1:]; auto.store(); auto._show_rules()
        auto.table.selectRow(0)
        auto.delete_rule()
        self.assertEqual(self.restored_rules(), [])

    def test_damaged_saved_rules_are_skipped(self):
        self.window.settings.setValue('automation_rules',
            '[{"trigger":"tag","beep_ms":99999},{"trigger":"moon"},7,{"trigger":"tag","outputs":{"9":"high"}}]')
        rules = self.restored_rules()
        self.assertEqual([rule.beep_ms for rule in rules], [10000])


if __name__ == '__main__':
    unittest.main()
