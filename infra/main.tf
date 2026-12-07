terraform {
  required_version = ">= 1.5"
  required_providers {
    aws = {
      source  = "hashicorp/aws"
      version = "~> 5.0"
    }
    cloudinit = {
      source  = "hashicorp/cloudinit"
      version = "~> 2.3"
    }
  }
}

provider "aws" {
  region = var.region
}

locals {
  server_dir = "${path.module}/../src/server"
  app_dir    = "/opt/bike-tracker"
}

data "aws_ssm_parameter" "al2023" {
  name = "/aws/service/ami-amazon-linux-latest/al2023-ami-kernel-default-x86_64"
}

data "aws_vpc" "default" {
  default = true
}

# Firewall: only the server port is open
resource "aws_security_group" "server" {
  name        = "bike-tracker-server"
  description = "Bike tracker server"
  vpc_id      = data.aws_vpc.default.id

  ingress {
    description = "Server and dashboard"
    from_port   = var.port
    to_port     = var.port
    protocol    = "tcp"
    cidr_blocks = var.allowed_cidrs
  }

  egress {
    from_port   = 0
    to_port     = 0
    protocol    = "-1"
    cidr_blocks = ["0.0.0.0/0"]
  }
}

resource "aws_iam_role" "server" {
  name = "bike-tracker-server"
  assume_role_policy = jsonencode({
    Version = "2012-10-17"
    Statement = [{
      Effect    = "Allow"
      Principal = { Service = "ec2.amazonaws.com" }
      Action    = "sts:AssumeRole"
    }]
  })
}

resource "aws_iam_role_policy_attachment" "ssm" {
  role       = aws_iam_role.server.name
  policy_arn = "arn:aws:iam::aws:policy/AmazonSSMManagedInstanceCore"
}

resource "aws_iam_instance_profile" "server" {
  name = "bike-tracker-server"
  role = aws_iam_role.server.name
}

# Service that runs the app
locals {
  service = <<-EOT
    [Unit]
    Description=Bike tracker server
    After=network-online.target

    [Service]
    User=bike
    WorkingDirectory=${local.app_dir}
    EnvironmentFile=/etc/bike-tracker.env
    # One worker: the app keeps its state in memory
    ExecStart=${local.app_dir}/venv/bin/gunicorn -w 1 --threads 8 -b 0.0.0.0:${var.port} server:app
    Restart=always

    [Install]
    WantedBy=multi-user.target
  EOT
}

# Boot script: copy the app, install it, run it as a service
data "cloudinit_config" "server" {
  gzip          = true
  base64_encode = true

  part {
    content_type = "text/cloud-config"
    content = yamlencode({
      write_files = concat(
        [
          for f in ["server.py", "dashboard.html", "requirements.txt"] : {
            path        = "${local.app_dir}/${f}"
            encoding    = "b64"
            content     = filebase64("${local.server_dir}/${f}")
            permissions = "0644"
          }
        ],
        [
          {
            path    = "/etc/systemd/system/bike-tracker.service"
            content = local.service
          },
          {
            # Secrets, readable by root only
            path        = "/etc/bike-tracker.env"
            permissions = "0600"
            content     = <<-EOT
              DASHBOARD_USER=${jsonencode(var.dashboard_user)}
              DASHBOARD_PASSWORD=${jsonencode(var.dashboard_password)}
              GATEWAY_API_KEY=${jsonencode(var.gateway_api_key)}
              HMAC_KEY=${jsonencode(var.hmac_key)}
              ENC_KEY=${jsonencode(var.enc_key)}
            EOT
          },
        ]
      )
      runcmd = [
        "useradd --system --no-create-home bike || true",
        "dnf install -y python3-pip",
        "python3 -m venv ${local.app_dir}/venv",
        "${local.app_dir}/venv/bin/pip install -r ${local.app_dir}/requirements.txt gunicorn",
        "chown -R bike:bike ${local.app_dir}",
        "systemctl daemon-reload",
        "systemctl enable --now bike-tracker",
      ]
    })
  }
}

resource "aws_instance" "server" {
  ami                    = data.aws_ssm_parameter.al2023.value
  instance_type          = var.instance_type
  vpc_security_group_ids = [aws_security_group.server.id]
  iam_instance_profile   = aws_iam_instance_profile.server.name
  user_data_base64       = data.cloudinit_config.server.rendered

  # Rebuild the instance when the code changes
  user_data_replace_on_change = true

  metadata_options {
    http_tokens = "required"
  }

  tags = {
    Name = "bike-tracker-server"
  }
}

# Fixed public IP so the gateway URL doesn't change
resource "aws_eip" "server" {
  instance = aws_instance.server.id
  domain   = "vpc"

  tags = {
    Name = "bike-tracker-server"
  }
}
