#
# The dependencies of this project have been moved into another Dockerfile that can be built
# separately. This image can be pushed to the HUB, speeding up codespace creation considerably.
#
FROM docker.io/psedoc/anyhttp:testing

# ==================================================================================================

#
# install some more interactive utils in the devcontainer
#
RUN apt-get update && export DEBIAN_FRONTEND=noninteractive && \
    apt-get -y install iputils-ping tmux btop valgrind gh && \
    apt-get clean && \
    rm -rf /var/lib/apt/lists/*

# ==================================================================================================

#
# What makes the documentation (cmake --build build --target docs): Doxygen for the comments in the
# headers, Debian's, and pip for Sphinx, Breathe and the theme, which the target installs on demand
# at the versions docs/requirements.txt pins, into a virtual environment of the build tree -- Debian's
# pip does not install into the system's Python (PEP 668). The Documentation job in
# .github/workflows/release.yml installs the same.
#
RUN apt-get update && export DEBIAN_FRONTEND=noninteractive && \
    apt-get -y install --no-install-recommends doxygen python3-pip python3-venv && \
    apt-get clean && \
    rm -rf /var/lib/apt/lists/*

# ==================================================================================================

#
# enable persistent bash history in container
#
# https://code.visualstudio.com/remote/advancedcontainers/persist-bash-history
#
# To actually make it persistent across re-creation of the container, you need to
# mount a volume to /commandhistory. You can do this in devcontainer.json like this:
#
# 	"mounts": [
# 		"source=cpp-devcontainer-bashhistory,target=/commandhistory,type=volume"
#   ]
#
ARG USERNAME=vscode
RUN SNIPPET="export PROMPT_COMMAND='history -a' && export HISTFILE=/commandhistory/.bash_history" \
    && mkdir /commandhistory \
    && touch /commandhistory/.bash_history \
    && chown -R $USERNAME /commandhistory \
    && echo "$SNIPPET" >> "/home/$USERNAME/.bashrc"

RUN echo "export LESS=RS" >/etc/profile.d/less.sh

#
# Copy .bash_aliases from .devcontainer to user's home
#
ARG USERNAME=vscode
COPY .bash_aliases /home/${USERNAME}/.bash_aliases
RUN chown $USERNAME:$USERNAME /home/${USERNAME}/.bash_aliases

# --------------------------------------------------------------------------------------------------

SHELL ["/bin/bash", "-c"]
