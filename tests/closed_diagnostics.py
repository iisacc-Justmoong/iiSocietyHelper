"""Run isolated local fixtures with a launcher that disconnected stderr."""
import os
import subprocess
import sys


def main(observation, controller, session):
    """Use the existing resource runner's private state and default SIGPIPE.

    Check routine observation, explicitly requested sync tracing and a
    failing session callback. Each fixture requires a subsequent operation.
    """
    cases = (
        (observation, "asynchronousStopPreservesSynchronousDeliveryAndAllowsRestart"),
        (controller, "failedStartupCanRetryTheSameContainer"),
        (session, "stateFailuresRetireOnlyTheirOwnRequest"),
    )
    failures = []
    for executable, case in cases:
        env = dict(os.environ, QT_FORCE_STDERR_LOGGING="1", SOCIETY_DISABLE_SESSION_RESTORE="1",
                   SOCIETY_SYNC_TRACE="1", QT_LOGGING_RULES="iisacc.society.helper.info=true")
        reader, writer = os.pipe()
        os.close(reader)
        try:
            result = subprocess.run([executable, case], env=env, stderr=writer, timeout=55,
                                    restore_signals=True, check=False)
        finally:
            os.close(writer)
        if result.returncode:
            failures.append(f"{case} returned {result.returncode}")
    if failures:
        raise SystemExit("\n".join(failures))


if __name__ == "__main__":
    main(*sys.argv[1:])
