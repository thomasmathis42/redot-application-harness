def can_build(env, platform):
    # Editor builds only. This module is compiled into the reference build alone (the
    # `reference` stage of tools/rah_build.py); it is never part of the RAH or stock builds.
    return env.editor_build


def configure(env):
    pass
