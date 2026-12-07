variable "region" {
  type    = string
  default = "us-east-1"
}

variable "instance_type" {
  type    = string
  default = "t3.micro"
}

variable "port" {
  description = "Port the server listens on (the gateway uses this)"
  type        = number
  default     = 5000
}

variable "allowed_cidrs" {
  description = "Who can reach the server (set your IP in terraform.tfvars)"
  type        = list(string)
  default     = ["0.0.0.0/0"]
}

variable "dashboard_user" {
  description = "Dashboard login username"
  type        = string
  default     = "admin"
}

variable "dashboard_password" {
  description = "Dashboard login password"
  type        = string
  sensitive   = true

  validation {
    condition     = length(var.dashboard_password) >= 8
    error_message = "Use a password of at least 8 characters."
  }
}

variable "gateway_api_key" {
  description = "API key the gateway sends (API_KEY in gateway.ino)"
  type        = string
  sensitive   = true
}

variable "hmac_key" {
  description = "Packet signing key as hex (HMAC_KEY in tracker.ino)"
  type        = string
  sensitive   = true

  validation {
    condition     = can(regex("^([0-9a-fA-F]{2})+$", var.hmac_key))
    error_message = "hmac_key must be hex, e.g. 00112233445566778899aabbccddeeff."
  }
}

variable "enc_key" {
  description = "AES-128 encryption key as hex (ENC_KEY in tracker.ino)"
  type        = string
  sensitive   = true

  validation {
    condition     = can(regex("^[0-9a-fA-F]{32}$", var.enc_key))
    error_message = "enc_key must be exactly 32 hex characters (16 bytes), e.g. 00112233445566778899aabbccddeeff."
  }
}
