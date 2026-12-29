FROM python:3.12-slim
RUN apt-get update && apt-get install -y --no-install-recommends ffmpeg && rm -rf /var/lib/apt/lists/*
RUN pip install --no-cache-dir yt-dlp
WORKDIR /app
COPY app.py ./
COPY public ./public
ENV PORT=8096
EXPOSE 8096
CMD ["python3", "app.py"]
