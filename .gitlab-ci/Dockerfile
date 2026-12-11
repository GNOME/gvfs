FROM fedora:rawhide

RUN dnf install -y --allowerasing dnf-plugins-core git gnome-desktop-testing dbus-daemon python3-twisted python3-gobject procps-ng bzip2 httpd mod_ssl openssh-server passwd gcc-c++ gcr-devel libarchive-devel \
 && dnf builddep -y gvfs \
 && dnf clean all

RUN dnf builddep -y glib \
 && dnf clean all \
 && git clone --depth 1 https://gitlab.gnome.org/GNOME/glib.git \
 && cd glib \
 && meson . _build --prefix=/usr \
 && ninja -C _build \
 && ninja -C _build install \
 && cd .. \
 && rm -rf glib

RUN dnf builddep -y glib-networking \
 && dnf clean all \
 && git clone --depth 1 https://gitlab.gnome.org/GNOME/glib-networking.git \
 && cd glib-networking \
 && meson . _build --prefix=/usr \
 && ninja -C _build \
 && ninja -C _build install \
 && cd .. \
 && rm -rf glib-networking

RUN dnf install -y rest0.7-devel uhttpmock-devel gobject-introspection-devel \
 && dnf clean all \
 && git clone --depth 1 https://gitlab.gnome.org/GNOME/msgraph \
 && cd msgraph \
 && meson . _msgraph --prefix=/usr -Dgtk_doc=false \
 && ninja -C _msgraph \
 && ninja -C _msgraph install \
 && cd .. \
 && rm -rf msgraph

RUN dnf install -y rest-devel \
 && dnf clean all \
 && git clone --depth 1 https://gitlab.gnome.org/GNOME/gnome-online-accounts \
 && cd gnome-online-accounts \
 && meson . build --prefix=/usr -Dgtk_doc=false \
 && ninja -C build \
 && ninja -C build install \
 && cd .. \
 && rm -rf gnome-online-accounts

RUN sed -i -e 's/# %wheel/%wheel/' /etc/sudoers
RUN useradd -G wheel -m user
RUN passwd -d user
USER user
WORKDIR /home/user
ENV USER user
ENV XDG_RUNTIME_DIR /home/user

RUN ssh-keygen -t rsa -q -N "" -f ~/.ssh/id_rsa
