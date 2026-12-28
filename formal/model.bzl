# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Tests of a model with its configuration changed."""

load("@bazel_skylib//rules:expand_template.bzl", "expand_template")
load("@dircachefs//third_party/tlaplus:tlc.bzl", "tlc_test")

def changed_model(name, config, change, **kwargs):
    """Checks a model with `config` changed.

    Args:
      name: the test's name.
      config: the configuration to change.
      change: what to replace in it, and by what. A text that `config` lacks
        changes nothing, and the test then only repeats that of `config`.
      **kwargs: the rest of tlc_test's arguments.
    """
    changed = name + "_config"
    expand_template(
        name = changed,
        out = name + ".cfg",
        substitutions = change,
        template = config,
    )
    tlc_test(
        name = name,
        config = changed,
        **kwargs
    )

def broken_model(name, violation, **kwargs):
    """Checks that TLC reports `violation` once a configuration is changed.

    Args:
      name: the test's name.
      violation: the text of TLC's report. A change that changes nothing makes
        the test fail, since the model then holds.
      **kwargs: the rest of changed_model's arguments.
    """
    changed_model(
        name = name,
        expect_violation = violation,
        **kwargs
    )
