FROM python:3.12-alpine
# zeroconf pinnato (minor): build riproducibili, API ServiceInfo stabile.
RUN pip install --no-cache-dir "zeroconf==0.131.*"
RUN adduser -D -h /home/ohnx ohnx && mkdir -p /data && chown ohnx:ohnx /data
WORKDIR /app
COPY hub.py .
ENV PYTHONUNBUFFERED=1
VOLUME /data
# Solo documentativo: con network_mode host EXPOSE e' ignorato.
EXPOSE 8321
# Porta fissa = default di hub.py; se la cambi via command:, aggiorna anche qui.
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s \
  CMD python -c "import urllib.request as u; u.urlopen('http://127.0.0.1:8321/ohnx', timeout=3)" || exit 1
USER ohnx
ENTRYPOINT ["python", "hub.py"]
CMD ["/data"]
