FROM python:3.12-alpine
RUN pip install --no-cache-dir zeroconf
WORKDIR /app
COPY hub.py .
ENV PYTHONUNBUFFERED=1
VOLUME /data
EXPOSE 8321
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s \
  CMD python -c "import urllib.request as u; u.urlopen('http://127.0.0.1:8321/ohnx', timeout=3)" || exit 1
ENTRYPOINT ["python", "hub.py"]
CMD ["/data"]
