"""Check LED/timer ordering in source without loading kernel modules."""

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MODULES = (
    ("01_gpio_interrupt_timer/kernel_module.c", "assign1_init", "assign1_exit"),
    ("02_char_device_driver/assign2.c", "assign2_open", "assign2_release"),
    ("03_security_system_pir/security_module.c", "assign3_init", "assign3_exit"),
)


class TimerOrderTest(unittest.TestCase):
    def function(self, source, name):
        match = re.search(rf"\b{name}\([^\n]*\) \{{\n(.*?)^}}", source, re.M | re.S)
        self.assertIsNotNone(match, name)
        return match[1]

    def critical_section(self, body):
        match = re.search(
            r"spin_lock_irqsave\((&\w+, \w+)\);(.*?)"
            r"spin_unlock_irqrestore\(\1\);", body, re.S
        )
        self.assertIsNotNone(match, "missing IRQ-safe lock/unlock pair")
        self.assertNotIn("return", match[2], "return would bypass unlock")
        self.assertNotIn("del_timer_sync(", match[2], "callback takes this lock")
        return match[1].split(",")[0], match[2]

    def assert_order(self, body, *steps):
        offset = 0
        for step in steps:
            offset = body.find(step, offset)
            self.assertGreaterEqual(offset, 0, f"missing or out of order: {step}")
            offset += len(step)

    def test_callbacks_and_transitions_share_irq_safe_lock(self):
        for (path, _, _), transitions in zip(MODULES, (
            ("irq_handler",), ("assign2_write",), ("pir_irq_handler", "sw_irq_handler"),
        )):
            with self.subTest(module=path):
                source = (ROOT / path).read_text(encoding="utf-8")
                lock, callback = self.critical_section(self.function(source, "timer_cb"))
                active_state = "alarm_status" if len(transitions) == 2 else "mode"
                self.assertIn(active_state, callback)
                self.assertIn("gpio_set_value(", callback)
                self.assertIn("mod_timer(", callback)
                for name in transitions:
                    body = self.function(source, name)
                    transition_lock, section = self.critical_section(body)
                    self.assertEqual(transition_lock, lock)
                    self.assertIn(active_state, section)
                    self.assertNotIn("del_timer_sync(", body)
                    if name == "assign2_write":
                        self.assert_order(body, "copy_from_user(", "spin_lock_irqsave(")
                    if name == "irq_handler":
                        self.assertIn("last_irq_time = jiffies", section)

    def test_stale_callback_leaves_new_schedule_and_leds_alone(self):
        for path, _, _ in MODULES:
            with self.subTest(module=path):
                source = (ROOT / path).read_text(encoding="utf-8")
                callback = self.function(source, "timer_cb")
                _, section = self.critical_section(callback)
                guard = re.search(r"if \(timer_pending\(timer\)\)\s+goto (\w+);", section)
                self.assertIsNotNone(guard, "old callback must skip a newly armed timer")
                self.assertLess(guard.end(), section.index("gpio_set_value("))
                self.assertLess(guard.end(), section.index("mod_timer("))
                self.assertTrue(section.rstrip().endswith(guard[1] + ":"))

    def test_leds_are_non_sleeping_and_direction_is_only_set_during_setup(self):
        for path, setup, _ in MODULES:
            with self.subTest(module=path):
                source = (ROOT / path).read_text(encoding="utf-8")
                init = self.function(source, setup)
                self.assertEqual(source.count("gpio_direction_output("), 1)
                self.assert_order(init, "gpio_cansleep(led[i])", "-EOPNOTSUPP", "gpio_direction_output(")

    def test_stop_clears_outputs_and_cancels_timer(self):
        for (path, _, _), stop, inactive in zip(
            MODULES, ("update_mode", "update_mode", "stop_alarm"),
            ("mode = new_mode", "mode = new_mode", "alarm_status = LOW"),
        ):
            with self.subTest(module=path):
                source = (ROOT / path).read_text(encoding="utf-8")
                body = self.function(source, stop)
                self.assert_order(body, inactive, "del_timer(", "gpio_set_value(led[i], LOW)")
                self.assertNotIn("del_timer_sync(", body)

    def test_teardown_waits_outside_lock_before_freeing_gpios(self):
        for path, setup, teardown in MODULES:
            with self.subTest(module=path):
                source = (ROOT / path).read_text(encoding="utf-8")
                body = self.function(source, teardown)
                if teardown != "assign2_release":
                    rollback = self.function(source, setup).split("err_resources:", 1)[1]
                    for cleanup in (body, rollback):
                        self.assert_order(cleanup[cleanup.rfind("free_irq("):],
                                          "free_irq(", "stop_timer()", "gpio_free(")
                    body = self.function(source, "stop_timer")
                self.critical_section(body)
                self.assert_order(body, "spin_unlock_irqrestore(", "del_timer_sync(")
                if teardown == "assign2_release":
                    self.assert_order(body, "del_timer_sync(", "gpio_free(")


if __name__ == "__main__":
    unittest.main()
