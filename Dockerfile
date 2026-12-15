FROM python:3.12-alpine
WORKDIR /srv
COPY web/ /srv/
ENV PORT=8080
EXPOSE 8080
CMD ["sh", "-c", "python3 -m http.server \"$PORT\" --directory /srv"]
